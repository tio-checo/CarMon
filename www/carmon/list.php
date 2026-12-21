<?php

declare(strict_types=1);

require_once __DIR__ . '/data/tokens.php';
const LIST_DATA_DIR = __DIR__ . '/data';

/* Return the log catalogue or a short error response. */
function list_reply(int $status, array $result): never
{
	http_response_code($status);
	header('Content-Type: application/json; charset=utf-8');
	header('Cache-Control: no-store');
	echo json_encode($result, JSON_PRETTY_PRINT |
	    JSON_UNESCAPED_SLASHES) . "\n";
	exit;
}

/* Use the same identifier rules as upload.php. */
function list_valid_id(string $id): bool
{
	return preg_match('/\A[A-Za-z0-9][A-Za-z0-9_-]{0,63}\z/', $id) === 1;
}

ini_set('display_errors', '0');

if (($_SERVER['REQUEST_METHOD'] ?? '') !== 'GET') {
	header('Allow: GET');
	list_reply(405, ['error' => 'GET required']);
}

if (LIST_TOKEN === 'CHANGE_ME' || LIST_TOKEN === '') {
	list_reply(500, ['error' => 'List token is not configured']);
}

$authorization = $_SERVER['HTTP_AUTHORIZATION'] ?? '';
if (!hash_equals('Bearer ' . LIST_TOKEN, $authorization)) {
	list_reply(401, ['error' => 'Unauthorized']);
}

/* Optionally restrict the catalogue to one device. */
$filter = $_GET['device'] ?? null;
if ($filter !== null && (!is_string($filter) || !list_valid_id($filter))) {
	list_reply(400, ['error' => 'Invalid device ID']);
}

try {
	if (!is_dir(LIST_DATA_DIR)) {
		throw new RuntimeException('Data directory is missing');
	}

	$logs = [];
	foreach (new DirectoryIterator(LIST_DATA_DIR) as $device_dir) {
		$device = $device_dir->getFilename();
		if ($device_dir->isLink() || !$device_dir->isDir() ||
		    !list_valid_id($device) ||
		    ($filter !== null && $device !== $filter)) {
			continue;
		}

		foreach (new DirectoryIterator($device_dir->getPathname())
		    as $session_dir) {
			$session = $session_dir->getFilename();
			if ($session_dir->isLink() || !$session_dir->isDir() ||
			    !list_valid_id($session)) {
				continue;
			}

			$count = 0;
			$bytes = 0;
			$first = null;
			$last = null;
			$updated = 0;

			/* Ignore locks, temporary uploads and unrelated files. */
			foreach (new DirectoryIterator($session_dir->getPathname())
			    as $file) {
				$name = $file->getFilename();
				if ($file->isLink() || !$file->isFile() ||
				    preg_match('/\A([0-9]{8})\.csv\z/',
				    $name, $match) !== 1 || $match[1] === '00000000') {
					continue;
				}

				$batch = $match[1];
				$count++;
				$bytes += $file->getSize();
				$updated = max($updated, $file->getMTime());
				if ($first === null || strcmp($batch, $first) < 0) {
					$first = $batch;
				}
				if ($last === null || strcmp($batch, $last) > 0) {
					$last = $batch;
				}
			}

			/* A session without a completed batch is not a log yet. */
			if ($count === 0) {
				continue;
			}

			$logs[] = [
				'device' => $device,
				'session' => $session,
				'batches' => $count,
				'bytes' => $bytes,
				'first_batch' => $first,
				'last_batch' => $last,
				'updated_at' => gmdate('Y-m-d\TH:i:s\Z', $updated)
			];
		}
	}

	usort($logs, fn(array $a, array $b): int =>
	    strcmp($a['device'], $b['device']) ?:
	    strcmp($a['session'], $b['session']));
} catch (Throwable $error) {
	error_log('CarMon list: ' . $error->getMessage());
	list_reply(500, ['error' => 'Cannot list logs']);
}

list_reply(200, ['logs' => $logs]);
