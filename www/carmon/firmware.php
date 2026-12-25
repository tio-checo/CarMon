<?php

declare(strict_types=1);

ini_set('display_errors', '0');
require_once __DIR__ . '/data/tokens.php';

const FIRMWARE_FILE = __DIR__ . '/data/obdII_esp32s3.bin';
const FIRMWARE_MAX_SIZE = 4 * 1024 * 1024;

/* Return JSON only before the binary transfer starts. */
function firmware_reply(int $status, string $message): never
{
	http_response_code($status);
	header('Content-Type: application/json; charset=utf-8');
	header('Cache-Control: no-store');
	echo json_encode(['error' => $message]) . "\n";
	exit;
}

if (($_SERVER['REQUEST_METHOD'] ?? '') !== 'GET') {
	header('Allow: GET');
	firmware_reply(405, 'GET required');
}

if (!defined('FIRMWARE_TOKEN') || FIRMWARE_TOKEN === 'CHANGE_ME' ||
    FIRMWARE_TOKEN === '') {
	firmware_reply(500, 'Firmware token is not configured');
}

$authorization = $_SERVER['HTTP_AUTHORIZATION'] ?? '';
if (!hash_equals('Bearer ' . FIRMWARE_TOKEN, $authorization)) {
	header('WWW-Authenticate: Bearer');
	firmware_reply(401, 'Unauthorized');
}

/* Reject symbolic links. */
if (is_link(FIRMWARE_FILE)) {
	firmware_reply(404, 'Firmware not found');
}

/* No firmware is currently available for download. */
if (!file_exists(FIRMWARE_FILE)) {
	http_response_code(204);
	header('Cache-Control: no-store');
	exit;
}

if (!is_file(FIRMWARE_FILE)) {
	firmware_reply(500, 'Invalid firmware file');
}

$fp = @fopen(FIRMWARE_FILE, 'rb');
if ($fp === false) {
	firmware_reply(500, 'Cannot open firmware');
}

/* Obtain the length from the same file descriptor used for transfer. */
$stat = fstat($fp);
$size = $stat['size'] ?? 0;
if ($size <= 0 || $size > FIRMWARE_MAX_SIZE) {
	fclose($fp);
	firmware_reply(500, 'Invalid firmware size');
}

/* Preserve the original image bytes and Content-Length. */
ini_set('zlib.output_compression', '0');
while (ob_get_level() > 0) {
	if (!ob_end_clean()) {
		fclose($fp);
		firmware_reply(500, 'Cannot disable output buffering');
	}
}

header('Content-Type: application/octet-stream');
header('Content-Length: ' . $size);
header('Cache-Control: private, no-store, no-transform');

fpassthru($fp);
fclose($fp);
