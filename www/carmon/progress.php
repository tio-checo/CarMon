<?php

declare(strict_types=1);

require_once __DIR__ . '/data/tokens.php';
const PROGRESS_DATA_DIR = __DIR__ . '/data';

/* Return a snapshot of confirmed upload progress or a short error. */
function progress_reply(int $status, array $result): never
{
	http_response_code($status);
	header('Content-Type: application/json; charset=utf-8');
	header('Cache-Control: no-store');
	echo json_encode($result, JSON_UNESCAPED_SLASHES) . "\n";
	exit;
}

/* Count only the contiguous prefix of completed, immutable CSV batches. */
function progress_position(string $dir): array
{
	$offset = 0;
	for ($number = 1; $number <= 99999999; $number++) {
		$file = $dir . '/' . sprintf('%08d', $number) . '.csv';
		if (is_link($file)) {
			throw new RuntimeException('Invalid batch file');
		}
		if (!file_exists($file)) {
			break;
		}
		if (!is_file($file)) {
			throw new RuntimeException('Invalid batch file');
		}
		$size = @filesize($file);
		if ($size === false || $size <= 0) {
			throw new RuntimeException('Cannot determine batch size');
		}
		$offset += $size;
	}
	return ['offset' => $offset, 'next_batch' => $number <= 99999999 ?
	    sprintf('%08d', $number) : null];
}

ini_set('display_errors', '0');
umask(0077);

if (($_SERVER['REQUEST_METHOD'] ?? '') !== 'GET') {
	header('Allow: GET');
	progress_reply(405, ['error' => 'GET required']);
}

if (PROGRESS_TOKEN === 'CHANGE_ME' || PROGRESS_TOKEN === '') {
	progress_reply(500, ['error' => 'Progress token is not configured']);
}

$authorization = $_SERVER['HTTP_AUTHORIZATION'] ?? '';
if (!hash_equals('Bearer ' . PROGRESS_TOKEN, $authorization)) {
	progress_reply(401, ['error' => 'Unauthorized']);
}

$device = $_SERVER['HTTP_X_DEVICE_ID'] ?? '';
if (preg_match('/\A[A-Za-z0-9][A-Za-z0-9_-]{0,63}\z/', $device) !== 1) {
	progress_reply(400, ['error' => 'Invalid device ID']);
}

$result = ['device' => $device, 'session' => null, 'inode' => null,
    'offset' => 0, 'next_batch' => '00000001'];
$lock = null;
try {
	if (!is_dir(PROGRESS_DATA_DIR)) {
		throw new RuntimeException('Data directory is missing');
	}

	$device_dir = PROGRESS_DATA_DIR . '/' . $device;
	if (is_link($device_dir)) {
		throw new RuntimeException('Invalid device directory');
	}
	if (file_exists($device_dir) && !is_dir($device_dir)) {
		throw new RuntimeException('Invalid device directory');
	}
	if (is_dir($device_dir)) {
		/* Share the device lock used exclusively by upload.php. */
		$lock = @fopen($device_dir . '/.lock', 'c');
		if ($lock === false || !flock($lock, LOCK_SH)) {
			throw new RuntimeException('Cannot lock device');
		}

		$last = 0;
		$inodes = [];
		$sequences = [];
		foreach (new DirectoryIterator($device_dir) as $entry) {
			$name = $entry->getFilename();
			if ($entry->isLink() || !$entry->isDir() ||
			    preg_match('/\Aobd-([0-9]{3})-[0-9]{14}\z/',
			    $name, $match) !== 1 || $match[1] === '000') {
				continue;
			}
			$file = $entry->getPathname() . '/.dlfs.json';
			if (is_link($file)) {
				throw new RuntimeException('Invalid DLFS metadata file');
			}
			if (!is_file($file)) {
				continue;
			}
			$text = @file_get_contents($file);
			if ($text === false) {
				throw new RuntimeException('Cannot read DLFS metadata');
			}
			$metadata = json_decode($text, true, 512, JSON_THROW_ON_ERROR);
			$sequence = (int)$match[1];
			if (!is_array($metadata) || !isset($metadata['inode']) ||
			    !is_int($metadata['inode']) || $metadata['inode'] < 0 ||
			    ($metadata['sequence'] ?? null) !== $sequence) {
				throw new RuntimeException('Invalid DLFS metadata');
			}
			$inode = $metadata['inode'];
			if (isset($inodes[$inode]) || isset($sequences[$sequence])) {
				throw new RuntimeException('Ambiguous DLFS session mapping');
			}
			$inodes[$inode] = true;
			$sequences[$sequence] = true;
			if ($sequence > $last) {
				$last = $sequence;
				$result['session'] = $name;
				$result['inode'] = $inode;
			}
		}
		if ($result['session'] !== null) {
			$position = progress_position($device_dir . '/' . $result['session']);
			$result['offset'] = $position['offset'];
			$result['next_batch'] = $position['next_batch'];
		}
	}
} catch (Throwable $error) {
	error_log('CarMon progress: ' . $error->getMessage());
	$result = ['error' => 'Cannot read upload progress'];
	$status = 500;
} finally {
	if (is_resource($lock)) {
		flock($lock, LOCK_UN);
		fclose($lock);
	}
}

progress_reply($status ?? 200, $result);
