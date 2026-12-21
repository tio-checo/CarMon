<?php

declare(strict_types=1);

require_once __DIR__ . '/data/tokens.php';
const UPLOAD_DATA_DIR = __DIR__ . '/data';
const UPLOAD_MAX_BYTES = 65536;

/* Return a short machine-readable response. */
function upload_reply(int $status, array $result): never
{
	http_response_code($status);
	header('Content-Type: application/json; charset=utf-8');
	header('Cache-Control: no-store');
	echo json_encode($result, JSON_UNESCAPED_SLASHES) . "\n";
	exit;
}

/* Accept only complete CSV records in the current logger format. */
function upload_check_csv(string $body): bool
{
	if ($body === '' || !str_ends_with($body, "\n")) {
		return false;
	}

	$lines = explode("\n", $body);
	array_pop($lines);
	foreach ($lines as $line) {
		if (preg_match('/\A[0-9]{17},[A-Z0-9]+,[\x20-\x7e]*\r?\z/',
		    $line) !== 1) {
			return false;
		}
	}
	return true;
}

/* Caller holds the device lock; ctime is only used for a new session name. */
function upload_dlfs_session(string $device_dir, int $inode, int $ctime): string
{
	$last = 0;
	$session = null;
	foreach (new DirectoryIterator($device_dir) as $entry) {
		$name = $entry->getFilename();
		if ($entry->isLink() || !$entry->isDir() ||
		    preg_match('/\Aobd-([0-9]{3})-[0-9]{14}\z/',
		    $name, $match) !== 1 || $match[1] === '000') {
			continue;
		}
		$last = max($last, (int)$match[1]);

		$file = $entry->getPathname() . '/.dlfs.json';
		if (!is_file($file)) {
			continue;
		}
		$text = @file_get_contents($file);
		if ($text === false) {
			throw new RuntimeException('Cannot read DLFS metadata');
		}
		$metadata = json_decode($text, true, 512, JSON_THROW_ON_ERROR);
		if (!is_array($metadata) || !isset($metadata['inode']) ||
		    !is_int($metadata['inode']) || $metadata['inode'] < 0) {
			throw new RuntimeException('Invalid DLFS metadata');
		}
		if ($metadata['inode'] === $inode) {
			if ($session !== null) {
				throw new DomainException('Multiple sessions for one inode');
			}
			$session = $name;
		}
	}
	if ($session !== null) {
		return $session;
	}
	if ($last === 999) {
		throw new DomainException('Session sequence exhausted (999)');
	}

	$sequence = $last + 1;
	$session = sprintf('obd-%03d-%s', $sequence, gmdate('YmdHis', $ctime));
	$metadata = json_encode(['sequence' => $sequence, 'inode' => $inode,
	    'ctime' => $ctime], JSON_THROW_ON_ERROR) . "\n";

	/* Publish the new directory together with its complete metadata. */
	$temp = $device_dir . '/.upload-' . bin2hex(random_bytes(16)) . '.tmp';
	if (!@mkdir($temp, 0700)) {
		throw new RuntimeException('Cannot create temporary session');
	}
	try {
		if (@file_put_contents($temp . '/.dlfs.json', $metadata) !==
		    strlen($metadata) || !@rename($temp, $device_dir . '/' . $session)) {
			throw new RuntimeException('Cannot save DLFS session');
		}
	} finally {
		if (is_dir($temp)) {
			@unlink($temp . '/.dlfs.json');
			@rmdir($temp);
		}
	}
	return $session;
}

ini_set('display_errors', '0');
umask(0077);

if (($_SERVER['REQUEST_METHOD'] ?? '') !== 'POST') {
	header('Allow: POST');
	upload_reply(405, ['error' => 'POST required']);
}

if (UPLOAD_TOKEN === 'CHANGE_ME' || UPLOAD_TOKEN === '') {
	upload_reply(500, ['error' => 'Upload token is not configured']);
}

$authorization = $_SERVER['HTTP_AUTHORIZATION'] ?? '';
if (!hash_equals('Bearer ' . UPLOAD_TOKEN, $authorization)) {
	upload_reply(401, ['error' => 'Unauthorized']);
}

$type = strtolower(trim(explode(';', $_SERVER['CONTENT_TYPE'] ?? '')[0]));
if ($type !== 'text/csv') {
	upload_reply(415, ['error' => 'Content-Type must be text/csv']);
}

$device = $_SERVER['HTTP_X_DEVICE_ID'] ?? '';
$batch = $_SERVER['HTTP_X_BATCH_ID'] ?? '';
if (preg_match('/\A[A-Za-z0-9][A-Za-z0-9_-]{0,63}\z/', $device) !== 1) {
	upload_reply(400, ['error' => 'Invalid device ID']);
}
if (preg_match('/\A[0-9]{8}\z/', $batch) !== 1 || $batch === '00000000') {
	upload_reply(400, ['error' => 'Batch ID must be 00000001..99999999']);
}

/* DLFS inode identifies the log; ctime is only used when creating its name. */
$options = ['options' => ['min_range' => 0]];
$inode = filter_var($_SERVER['HTTP_X_DLFS_INODE'] ?? null,
    FILTER_VALIDATE_INT, $options);
$options['options']['max_range'] = 253402300799;
$ctime = filter_var($_SERVER['HTTP_X_DLFS_CTIME'] ?? null,
    FILTER_VALIDATE_INT, $options);
if ($inode === false || $ctime === false) {
	upload_reply(400, ['error' => 'Invalid or missing DLFS metadata']);
}

/* Read at most one byte beyond the limit, including chunked requests. */
$body = file_get_contents('php://input', false, null, 0,
    UPLOAD_MAX_BYTES + 1);
if ($body === false) {
	upload_reply(400, ['error' => 'Cannot read request body']);
}
if (strlen($body) > UPLOAD_MAX_BYTES) {
	upload_reply(413, ['error' => 'Batch exceeds 65536 bytes']);
}
if (!upload_check_csv($body)) {
	upload_reply(400, ['error' => 'Invalid or incomplete CSV records']);
}

$lock = null;
$temp = null;
try {
	/* Create data/ and protect it from HTTP access before using upload.php. */
	if (!is_dir(UPLOAD_DATA_DIR)) {
		throw new RuntimeException('Data directory is missing');
	}

	$device_dir = UPLOAD_DATA_DIR . '/' . $device;
	if (!is_dir($device_dir) && !@mkdir($device_dir, 0700) &&
	    !is_dir($device_dir)) {
		throw new RuntimeException('Cannot create device directory');
	}

	/* Serialize session allocation and batch publication for this device. */
	$lock = @fopen($device_dir . '/.lock', 'c');
	if ($lock === false || !flock($lock, LOCK_EX)) {
		throw new RuntimeException('Cannot lock device');
	}

	$session = upload_dlfs_session($device_dir, $inode, $ctime);
	$dir = $device_dir . '/' . $session;

	$file = $dir . '/' . $batch . '.csv';
	if (is_file($file)) {
		$previous = @file_get_contents($file);
		if ($previous === false) {
			throw new RuntimeException('Cannot read existing batch');
		}
		if ($previous !== $body) {
			$status = 409;
			$result = ['error' => 'Batch ID already has different data'];
		} else {
			$status = 200;
			$result = ['status' => 'duplicate', 'batch' => $batch];
		}
	} else {
		/* Publish a completed file; readers must ignore temporary files. */
		$temp = $dir . '/.upload-' . bin2hex(random_bytes(16)) . '.tmp';
		if (@file_put_contents($temp, $body) !== strlen($body) ||
		    !@rename($temp, $file)) {
			throw new RuntimeException('Cannot save batch');
		}
		$temp = null;
		$status = 201;
		$result = ['status' => 'stored', 'batch' => $batch,
		    'bytes' => strlen($body)];
	}
	$result['session'] = $session;
} catch (DomainException $error) {
	$status = 409;
	$result = ['error' => $error->getMessage()];
} catch (Throwable $error) {
	error_log('CarMon upload: ' . $error->getMessage());
	$status = 500;
	$result = ['error' => 'Storage error'];
} finally {
	if ($temp !== null) {
		@unlink($temp);
	}
	if (is_resource($lock)) {
		flock($lock, LOCK_UN);
		fclose($lock);
	}
}

upload_reply($status, $result);
