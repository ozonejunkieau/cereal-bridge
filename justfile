# cereal-bridge — ESP-IDF project commands
# Requires: eim (brew install eim) with ESP-IDF v5.4 installed
#
# Board argument selects the sdkconfig.defaults.<board> overlay:
#   just build m5stack
#   just build olimex
#   just build esp32p4   (requires 'idf.py set-target esp32p4' before first build)

idf := "source ~/.espressif/tools/activate_idf_v5.4.sh 2>/dev/null && python3 ~/.espressif/v5.4/esp-idf/tools/idf.py"
port := env("SERIAL_PORT", "/dev/tty.usbserial-0001")

# List available recipes
default:
    @just --list

# Build firmware (board: m5stack | olimex | esp32p4)
build board:
    {{idf}} -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.{{board}}" build

# Flash firmware to device (board: m5stack | olimex | esp32p4)
flash board:
    {{idf}} -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.{{board}}" -p {{port}} flash

# Build, flash, and monitor (board: m5stack | olimex | esp32p4)
run board:
    {{idf}} -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.{{board}}" build
    {{idf}} -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.{{board}}" -p {{port}} flash monitor

# Monitor serial output (Ctrl+] to exit)
monitor:
    {{idf}} -p {{port}} monitor

# Set target to ESP32
set-target:
    {{idf}} set-target esp32

# Full clean build
clean:
    {{idf}} fullclean

# Fetch/update managed components
update-deps:
    {{idf}} update-dependencies
