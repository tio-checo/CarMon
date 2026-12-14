<?php

declare(strict_types=1);

const UPLOAD_TOKEN = 'CHANGE_ME';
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
$session = $_SERVER['HTTP_X_SESSION_ID'] ?? '';
$batch = $_SERVER['HTTP_X_BATCH_ID'] ?? '';

/* Identifiers are also directory names; reject paths and separators. */
foreach ([$device, $session] as $id) {
	if (preg_match('/\A[A-Za-z0-9][A-Za-z0-9_-]{0,63}\z/', $id) !== 1) {
		upload_reply(400, ['error' => 'Invalid device or session ID']);
	}
}
if (preg_match('/\A[0-9]{8}\z/', $batch) !== 1 || $batch === '00000000') {
	upload_reply(400, ['error' => 'Batch ID must be 00000001..99999999']);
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

	$dir = UPLOAD_DATA_DIR . '/' . $device . '/' . $session;
	if (!is_dir($dir) && !@mkdir($dir, 0700, true) && !is_dir($dir)) {
		throw new RuntimeException('Cannot create session directory');
	}

	/* Serialize the duplicate check and publication within this session. */
	$lock = @fopen($dir . '/.lock', 'c');
	if ($lock === false || !flock($lock, LOCK_EX)) {
		throw new RuntimeException('Cannot lock session');
	}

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
