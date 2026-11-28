# usb — ESP-IDF's USB host library, vendored for the ESP32-S3 builds

Upstream: ESP-IDF **v5.5.6** `components/usb` (Apache-2.0, the ESP-IDF
license), the copy in the PlatformIO package `framework-espidf`
(`version.txt` 5.5.6) that the S3 project builds against. Listed in
`s3/CMakeLists.txt` EXTRA_COMPONENT_DIRS, so the S3 firmware uses it in place
of IDF's `components/usb`. The S3 updater project (`s3/updater/`) does not
list it: it runs no host mode. The T-Display P4 builds `p4/libraries/usb`,
which also carries the split-transaction edits (its MESHPUNK.md).

Copied: every file but `test_apps/` and `host_test/` (checked identical with
`diff -r` on 2026-11-28). No file is edited.
