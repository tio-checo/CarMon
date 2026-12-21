<?php

declare(strict_types=1);

require_once __DIR__ . '/data/tokens.php';
const DOWNLOAD_DATA_DIR = __DIR__ . '/data';

/* Errors are JSON; successful responses contain only the original CSV. */
function download_reply(int $status, string $message): never
{
	http_response_code($status);
	header('Content-Type: application/json; charset=utf-8');
	header('Cache-Control: no-store');
	echo json_encode(['error' => $message]) . "\n";
	exit;
}

/* Use the same identifier rules as upload.php and list.php. */
function download_valid_id(mixed $id): bool
{
	return is_string($id) &&
	    preg_match('/\A[A-Za-z0-9][A-Za-z0-9_-]{0,63}\z/', $id) === 1;
}

ini_set('display_errors', '0');

if (($_SERVER['REQUEST_METHOD'] ?? '') !== 'GET') {
	header('Allow: GET');
	download_reply(405, 'GET required');
}

if (DOWNLOAD_TOKEN === 'CHANGE_ME' || DOWNLOAD_TOKEN === '') {
	download_reply(500, 'Download token is not configured');
}

$authorization = $_SERVER['HTTP_AUTHORIZATION'] ?? '';
if (!hash_equals('Bearer ' . DOWNLOAD_TOKEN, $authorization)) {
	download_reply(401, 'Unauthorized');
}

$device = $_GET['device'] ?? null;
$session = $_GET['session'] ?? null;
if (!download_valid_id($device) || !download_valid_id($session)) {
	download_reply(400, 'Invalid device or session ID');
}

try {
	if (!is_dir(DOWNLOAD_DATA_DIR)) {
		throw new RuntimeException('Data directory is missing');
	}

	$device_dir = DOWNLOAD_DATA_DIR . '/' . $device;
	$dir = $device_dir . '/' . $session;
	if (is_link($device_dir) || is_link($dir) || !is_dir($dir)) {
		download_reply(404, 'Log not found');
	}

	/* Snapshot completed batches. Published CSV files are immutable. */
	$files = [];
	$total = 0;
	foreach (new DirectoryIterator($dir) as $file) {
		$name = $file->getFilename();
		if ($file->isLink() || !$file->isFile() ||
		    preg_match('/\A([0-9]{8})\.csv\z/', $name, $match) !== 1 ||
		    $match[1] === '00000000') {
			continue;
		}

		$size = $file->getSize();
		if ($size === false || !$file->isReadable()) {
			throw new RuntimeException('Cannot read batch');
		}
		$files[$name] = $size;
		$total += $size;
	}
	if ($files === []) {
		download_reply(404, 'Log has no completed batches');
	}
	ksort($files, SORT_STRING);

	/* Stream the response without accumulating the whole log in RAM. */
	ini_set('zlib.output_compression', '0');
	while (ob_get_level() > 0) {
		if (!ob_end_clean()) {
			throw new RuntimeException('Cannot disable output buffering');
		}
	}
} catch (Throwable $error) {
	error_log('CarMon download: ' . $error->getMessage());
	download_reply(500, 'Cannot prepare log download');
}

header('Content-Type: text/csv; charset=utf-8');
header('Content-Disposition: attachment; filename="obd-' .
    $device . '-' . $session . '.csv"');
header('Content-Length: ' . $total);
header('Cache-Control: no-store');
header('X-Content-Type-Options: nosniff');
header('X-CarMon-Batches: ' . count($files));

/* New uploads may continue; this response uses only the captured file list. */
foreach ($files as $name => $size) {
	$input = null;
	try {
		$input = @fopen($dir . '/' . $name, 'rb');
		if ($input === false || @fpassthru($input) !== $size) {
			throw new RuntimeException('Cannot send batch ' . $name);
		}
	} catch (Throwable $error) {
		/* Do not append a JSON error to a partially transmitted CSV. */
		error_log('CarMon download: ' . $error->getMessage());
		exit;
	} finally {
		if (is_resource($input)) {
			fclose($input);
		}
	}
}
