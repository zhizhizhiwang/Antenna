/* The upload endpoint and the firmware compare this section with the declared
 * build profile. The module linker retains it even when stripping symbols. */
__attribute__((section(".antenna"), used))
const char antenna_profile_note[] = "antenna-host@2\0antenna-s3-build@3\0esp32s3";
