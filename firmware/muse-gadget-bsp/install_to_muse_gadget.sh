#!/usr/bin/env bash
# OpenGND S1 (SKU-01) Muse Gadget SDK Community BSP Self-Test & Idempotent Installer
# Usage:
#   ./install_to_muse_gadget.sh --selftest
#   ./install_to_muse_gadget.sh <path_to_muse_gadget_sdk>

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
PINS_HEADER="${REPO_ROOT}/hardware/board_pins.h"
PARTITIONS_CSV="${REPO_ROOT}/hardware/partitions_opengnd.csv"
BOARD_C="${SCRIPT_DIR}/board_opengnd_sku01.c"
SDKCONFIG_OVERLAY="${SCRIPT_DIR}/sdkconfig.muse-opengnd-sku01"
GUIDE_MD="${SCRIPT_DIR}/opengnd-sku01.md"
README_MD="${SCRIPT_DIR}/README.md"

usage() {
    cat <<EOF
OpenGND S1 (SKU-01) · Muse Gadget SDK Community BSP Installer

Usage:
  $(basename "$0") --selftest
      Validate board_opengnd_sku01.c pins against hardware/board_pins.h,
      validate sdkconfig.muse-opengnd-sku01 and opengnd-sku01.md against
      upstream facebookincubator/muse-gadget-sdk rules, and run an end-to-end
      idempotent patch verification inside a temporary mock upstream tree.

  $(basename "$0") <path_to_muse_gadget_sdk>
      Copy board files into <muse-gadget-sdk>/esp32/ and idempotently patch
      Kconfig, CMakeLists.txt, idf_component.yml, tools/muse/board.sh, and
      tools/muse/ports.py.
EOF
}

resolve_esp32_dir() {
    local target="$1"
    if [[ -f "${target}/esp32/components/muse/muse_board.h" ]]; then
        echo "${target}/esp32"
        return 0
    fi
    if [[ -f "${target}/components/muse/muse_board.h" ]]; then
        echo "${target}"
        return 0
    fi
    return 1
}

patch_upstream_tree() {
    local esp32_dir="$1"

    mkdir -p "${esp32_dir}/components/muse/boards"
    mkdir -p "${esp32_dir}/devices/guides"

    cp -f "${BOARD_C}" "${esp32_dir}/components/muse/boards/board_opengnd_sku01.c"
    cp -f "${SDKCONFIG_OVERLAY}" "${esp32_dir}/devices/sdkconfig.muse-opengnd-sku01"
    cp -f "${GUIDE_MD}" "${esp32_dir}/devices/guides/opengnd-sku01.md"
    cp -f "${PARTITIONS_CSV}" "${esp32_dir}/partitions_opengnd_sku01.csv"

    python3 - "${esp32_dir}" <<'PY'
import re
import sys
from pathlib import Path

esp32 = Path(sys.argv[1])

# 1. Patch components/muse/Kconfig
kconfig_path = esp32 / "components/muse/Kconfig"
kconfig_text = kconfig_path.read_text(encoding="utf-8")

choice_entry = (
    '        config MUSE_BOARD_OPENGND_SKU01\n'
    '            bool "OpenGND S1 (ESP32-S3-N16R8, 320x240 touch LCD, rotary crown, ES8311+ES7210)"\n'
    '            depends on IDF_TARGET_ESP32S3\n'
)
if "config MUSE_BOARD_OPENGND_SKU01" not in kconfig_text:
    m = re.search(r'(^[ \t]*endchoice\b)', kconfig_text, re.M)
    if not m:
        raise SystemExit("Anchor 'endchoice' not found in components/muse/Kconfig")
    kconfig_text = kconfig_text[:m.start()] + "\n" + choice_entry + kconfig_text[m.start():]

id_entry = '        default "opengnd_sku01" if MUSE_BOARD_OPENGND_SKU01\n'
if 'default "opengnd_sku01" if MUSE_BOARD_OPENGND_SKU01' not in kconfig_text:
    m = re.search(r'(^[ \t]*default "none"\s*$)', kconfig_text, re.M)
    if not m:
        raise SystemExit('Anchor \'default "none"\' not found in components/muse/Kconfig')
    kconfig_text = kconfig_text[:m.start()] + id_entry + kconfig_text[m.start():]

kconfig_path.write_text(kconfig_text, encoding="utf-8")

# 2. Patch components/muse/CMakeLists.txt
cmake_path = esp32 / "components/muse/CMakeLists.txt"
cmake_text = cmake_path.read_text(encoding="utf-8")
if "CONFIG_MUSE_BOARD_OPENGND_SKU01" not in cmake_text:
    # Find the board-selection elseif chain closing endif()
    m_start = re.search(r'^\s*if\(CONFIG_MUSE_BOARD_', cmake_text, re.M)
    if not m_start:
        raise SystemExit("Anchor 'if(CONFIG_MUSE_BOARD_' not found in components/muse/CMakeLists.txt")
    # Track nested if/endif depth from m_start
    pos = m_start.start()
    depth = 0
    insert_at = None
    for line_m in re.finditer(r'[^\n]*\n?', cmake_text[pos:]):
        line = line_m.group(0)
        if not line:
            break
        stripped = line.strip()
        if re.match(r'^if\s*\(', stripped):
            depth += 1
        elif re.match(r'^endif\s*\(', stripped):
            depth -= 1
            if depth == 0:
                insert_at = pos + line_m.start()
                break
    if insert_at is None:
        raise SystemExit("Closing endif() for CONFIG_MUSE_BOARD_* chain not found in CMakeLists.txt")
    snippet = (
        '    elseif(CONFIG_MUSE_BOARD_OPENGND_SKU01)\n'
        '        list(APPEND srcs "boards/board_opengnd_sku01.c")\n'
    )
    cmake_text = cmake_text[:insert_at] + snippet + cmake_text[insert_at:]
    cmake_path.write_text(cmake_text, encoding="utf-8")

# 3. Patch components/muse/idf_component.yml (add opengnd_sku01 to esp_lvgl_adapter rule)
yml_path = esp32 / "components/muse/idf_component.yml"
yml_text = yml_path.read_text(encoding="utf-8")
if "opengnd_sku01" not in yml_text:
    m = re.search(
        r'(espressif/esp_lvgl_adapter:\s*\n(?:\s+.*\n)*?\s+-\s+if:\s+"\$CONFIG\{MUSE_BOARD_ID\}\s+in\s+\[)([^\]]+)(\]")',
        yml_text,
    )
    if not m:
        raise SystemExit("Anchor espressif/esp_lvgl_adapter MUSE_BOARD_ID rule not found in idf_component.yml")
    yml_text = (
        yml_text[: m.end(2)]
        + ', \\"opengnd_sku01\\"'
        + yml_text[m.start(3) :]
    )
    yml_path.write_text(yml_text, encoding="utf-8")

# 4. Patch tools/muse/board.sh
board_sh_path = esp32 / "tools/muse/board.sh"
board_sh_text = board_sh_path.read_text(encoding="utf-8")
if "opengnd-sku01)" not in board_sh_text:
    m_usage = re.search(r'(board=\$\{2:\?[^}]+)(\})', board_sh_text)
    if m_usage and "opengnd-sku01" not in m_usage.group(1):
        board_sh_text = (
            board_sh_text[: m_usage.end(1)]
            + "|opengnd-sku01"
            + board_sh_text[m_usage.start(2) :]
        )
    m_case = re.search(r'^([ \t]*\*\)\s*echo\s+"unknown board)', board_sh_text, re.M)
    if not m_case:
        raise SystemExit("Anchor '*) echo \"unknown board' not found in tools/muse/board.sh")
    case_entry = "    opengnd-sku01) profile=opengnd-sku01; target=esp32s3 ;;\n"
    board_sh_text = board_sh_text[: m_case.start()] + case_entry + board_sh_text[m_case.start():]
    board_sh_path.write_text(board_sh_text, encoding="utf-8")

# 5. Patch tools/muse/ports.py
ports_py_path = esp32 / "tools/muse/ports.py"
ports_py_text = ports_py_path.read_text(encoding="utf-8")
if '"opengnd-sku01":' not in ports_py_text:
    m_usb = re.search(r'(USB\s*=\s*\{.*?\n)(\})', ports_py_text, re.S)
    if not m_usb:
        raise SystemExit("Anchor 'USB = {...}' not found in tools/muse/ports.py")
    usb_entry = '    "opengnd-sku01": USJ,\n'
    ports_py_text = ports_py_text[: m_usb.start(2)] + usb_entry + ports_py_text[m_usb.start(2):]

m_cmds = re.search(r'(COMMANDS\s*=\s*\([^\)]*)(\))', ports_py_text, re.S)
if not m_cmds:
    raise SystemExit("Anchor 'COMMANDS = (...)' not found in tools/muse/ports.py")
if '"opengnd-sku01"' not in m_cmds.group(1):
    ports_py_text = (
        ports_py_text[: m_cmds.end(1)]
        + ', "opengnd-sku01"'
        + ports_py_text[m_cmds.start(2):]
    )
ports_py_path.write_text(ports_py_text, encoding="utf-8")
PY
}

run_selftest() {
    echo "[selftest] Verifying OpenGND S1 (SKU-01) Muse Gadget SDK Community BSP..."

    # Phase 1: Validate local deliverables, pin parity, sdkconfig, and guide policy
    python3 - "${PINS_HEADER}" "${PARTITIONS_CSV}" "${BOARD_C}" "${SDKCONFIG_OVERLAY}" "${GUIDE_MD}" "${README_MD}" <<'PY'
import re
import sys
from pathlib import Path

pins_path, part_path, board_c_path, sdkcfg_path, guide_path, readme_path = [Path(p) for p in sys.argv[1:7]]
for p in (pins_path, part_path, board_c_path, sdkcfg_path, guide_path, readme_path):
    if not p.is_file():
        raise SystemExit(f"Missing required file: {p}")

def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//.*", "", text)
    return text

def parse_defines(path: Path):
    raw_defs = {}
    for line in strip_comments(path.read_text(encoding="utf-8")).splitlines():
        m = re.match(r"^\s*#define\s+([A-Za-z0-9_]+)\s+(.+?)\s*$", line)
        if m:
            raw_defs[m.group(1)] = m.group(2).strip()
    env = {
        "SPI3_HOST": 2,
        "I2C_NUM_1": 1,
        "I2S_NUM_1": 1,
        "GPIO_NUM_NC": -1,
    }
    for gpio in range(49):
        env[f"GPIO_NUM_{gpio}"] = gpio
    for ch in range(10):
        env[f"ADC_CHANNEL_{ch}"] = ch
    for _ in range(8):
        progressed = False
        for k, expr in raw_defs.items():
            if k in env:
                continue
            if expr.startswith('"') and expr.endswith('"'):
                env[k] = expr.strip('"')
                progressed = True
            elif expr in env:
                env[k] = env[expr]
                progressed = True
            elif re.fullmatch(r"[0-9A-Za-z_xXa-fA-F\s\(\)\*\+\-\/]+", expr):
                try:
                    val = eval(expr, {"__builtins__": {}}, env)
                    if isinstance(val, (int, float)):
                        env[k] = int(val)
                        progressed = True
                except Exception:
                    pass
        if not progressed:
            break
    return env

pins = parse_defines(pins_path)
bsp = parse_defines(board_c_path)

pin_pairs = [
    ("BOARD_PWR_HOLD_PIN", "PWR_HOLD_GPIO"),
    ("BOARD_BAT_ADC_PIN", "BATT_ADC_GPIO"),
    ("BOARD_BAT_ADC_CHANNEL", "BATT_ADC_CHANNEL"),
    ("BOARD_BAT_CHG_STAT_PIN", "CHARGE_GPIO"),
    ("BOARD_I2C_PORT", "I2C_PORT"),
    ("BOARD_I2C_PIN_SDA", "I2C_SDA"),
    ("BOARD_I2C_PIN_SCL", "I2C_SCL"),
    ("BOARD_I2C_FREQ_HZ", "I2C_FREQ_HZ"),
    ("BOARD_LCD_H_RES", "LCD_H_RES"),
    ("BOARD_LCD_V_RES", "LCD_V_RES"),
    ("BOARD_LCD_SPI_HOST", "LCD_HOST"),
    ("BOARD_LCD_PIXEL_CLOCK_HZ", "LCD_PCLK_HZ"),
    ("BOARD_LCD_PIN_MOSI", "LCD_MOSI"),
    ("BOARD_LCD_PIN_SCLK", "LCD_SCLK"),
    ("BOARD_LCD_PIN_CS", "LCD_CS"),
    ("BOARD_LCD_PIN_DC", "LCD_DC"),
    ("BOARD_LCD_PIN_RST", "LCD_RST"),
    ("BOARD_LCD_PIN_TE", "LCD_TE"),
    ("BOARD_LCD_PIN_BL", "LCD_BL"),
    ("BOARD_LCD_BL_PWM_FREQ_HZ", "LCD_BL_FREQ_HZ"),
    ("BOARD_TOUCH_I2C_ADDR", "TOUCH_I2C_ADDR"),
    ("BOARD_TOUCH_PIN_INT", "TOUCH_INT_GPIO"),
    ("BOARD_I2S_PORT", "I2S_PORT"),
    ("BOARD_I2S_PIN_MCLK", "I2S_MCLK"),
    ("BOARD_I2S_PIN_BCLK", "I2S_BCLK"),
    ("BOARD_I2S_PIN_WS", "I2S_WS"),
    ("BOARD_I2S_PIN_DOUT", "I2S_DOUT"),
    ("BOARD_I2S_PIN_DIN", "I2S_DIN"),
    ("BOARD_PA_ENABLE_PIN", "PA_EN_GPIO"),
    ("BOARD_ENC_BTN_PIN", "TALK_GPIO"),
    ("BOARD_BTN_PIN_SETTINGS", "AUX_GPIO"),
    ("BOARD_BTN_PIN_RETURN", "RETURN_GPIO"),
    ("BOARD_ENC_PIN_A", "ENC_A_GPIO"),
    ("BOARD_ENC_PIN_B", "ENC_B_GPIO"),
]

mismatches = []
for src_k, dst_k in pin_pairs:
    if src_k not in pins or dst_k not in bsp:
        mismatches.append(f"Missing macro {src_k} or {dst_k}")
    elif pins[src_k] != bsp[dst_k]:
        mismatches.append(f"{src_k}={pins[src_k]} != {dst_k}={bsp[dst_k]}")
if mismatches:
    raise SystemExit("Pin parity check FAILED:\n  - " + "\n  - ".join(mismatches))

board_src = board_c_path.read_text(encoding="utf-8")
required_syms = [
    "SPDX-License-Identifier: Apache-2.0",
    "rtc_gpio_init(GPIO_NUM_7)",
    "rtc_gpio_set_level(GPIO_NUM_7, 1)",
    "rtc_gpio_hold_en(GPIO_NUM_7)",
    "rtc_gpio_hold_dis(GPIO_NUM_7)",
    "rtc_gpio_set_level(GPIO_NUM_7, 0)",
    "gpio_deep_sleep_hold_en()",
    "ES8311_CODEC_DEFAULT_ADDR",
    "ES7210_CODEC_DEFAULT_ADDR",
    "muse_board_t",
    "muse_board_get",
    "display_start",
    "audio_init",
    "poll_buttons",
    "wait_buttons",
    "read_power",
    "power_off",
]
for sym in required_syms:
    if sym not in board_src:
        raise SystemExit(f"Missing required symbol {sym!r} in {board_c_path.name}")
print(f"[selftest] PASS 1/4: {len(pin_pairs)} pin/param definitions & {len(required_syms)} BSP symbols verified")

sdk_text = sdkcfg_path.read_text(encoding="utf-8")
required_cfg = [
    'CONFIG_IDF_TARGET="esp32s3"',
    'CONFIG_MUSE_DEVICE_MODEL_ID="muse-gadget-opengnd-sku01"',
    'CONFIG_MUSE_BOARD_OPENGND_SKU01=y',
    'CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y',
    'CONFIG_ESPTOOLPY_FLASHMODE_QIO=y',
    'CONFIG_SPIRAM=y',
    'CONFIG_SPIRAM_MODE_OCT=y',
    'CONFIG_SPIRAM_SPEED_80M=y',
    'CONFIG_PARTITION_TABLE_OFFSET=0x10000',
    'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_opengnd_sku01.csv"',
    'CONFIG_MUSE_DEVICE_GUIDE="devices/guides/opengnd-sku01.md"',
]
for item in required_cfg:
    if item not in sdk_text:
        raise SystemExit(f"Missing required sdkconfig line: {item}")
if "CONFIG_GADGET_SDK_TOKEN=" in sdk_text:
    raise SystemExit("Never hardcode CONFIG_GADGET_SDK_TOKEN inside sdkconfig.muse-opengnd-sku01")
print(f"[selftest] PASS 2/4: sdkconfig.muse-opengnd-sku01 verified ({len(required_cfg)} required flags)")

guide_raw = guide_path.read_text(encoding="utf-8")
guide_stripped = re.sub(r"^\s*<!--.*?-->\s*", "", guide_raw, count=1, flags=re.S)
if len(guide_stripped.encode("utf-8")) > 2048:
    raise SystemExit("opengnd-sku01.md exceeds upstream 2048-byte guide cap")
if re.search(r"https?://|www\.|<[A-Za-z!/]|^\s*(```|~~~)|[\x00-\x09\x0b-\x1f\x7f-\x9f]", guide_stripped, re.M):
    raise SystemExit("opengnd-sku01.md violates upstream guide formatting rules (URL/HTML/codeblock/ctrl)")
if not guide_stripped.startswith("# ") or len(re.findall(r"^# ", guide_stripped, re.M)) != 1:
    raise SystemExit("opengnd-sku01.md must start with exactly one top-level '# ' heading")
if "hatch" in guide_stripped.lower():
    raise SystemExit("opengnd-sku01.md must say 'Muse', never 'Hatch'")
print(f"[selftest] PASS 3/4: opengnd-sku01.md complies with upstream guide policy ({len(guide_stripped.encode('utf-8'))} bytes)")
PY

    # Phase 2: Build mock upstream skeleton in mktemp -d, run patcher twice, verify injection & idempotency
    local tmp_mock
    tmp_mock="$(mktemp -d)"
    trap "rm -rf '${tmp_mock}'" EXIT

    local mock_root="${tmp_mock}/muse-gadget-sdk"
    local mock_esp32="${mock_root}/esp32"
    mkdir -p "${mock_esp32}/components/muse/boards" \
             "${mock_esp32}/devices/guides" \
             "${mock_esp32}/tools/muse"

    cat > "${mock_esp32}/components/muse/muse_board.h" <<'EOF'
#pragma once
typedef struct { const char *name; } muse_board_t;
const muse_board_t *muse_board_get(void);
EOF

    cat > "${mock_esp32}/components/muse/Kconfig" <<'EOF'
menu "Muse"
    choice MUSE_BOARD
        prompt "Board with the full UI"
        default MUSE_BOARD_NONE

        config MUSE_BOARD_NONE
            bool "None"

        config MUSE_BOARD_WAVESHARE_S3_LCD_35
            bool "Waveshare ESP32-S3-Touch-LCD-3.5"
            depends on IDF_TARGET_ESP32S3
    endchoice

    config MUSE_BOARD_ID
        string
        default "waveshare_s3_lcd_35" if MUSE_BOARD_WAVESHARE_S3_LCD_35
        default "none"
endmenu
EOF

    cat > "${mock_esp32}/components/muse/CMakeLists.txt" <<'EOF'
set(srcs)
if(CONFIG_MUSE_ENABLED)
    list(APPEND srcs "muse_app.c")
    if(CONFIG_MUSE_BOARD_WAVESHARE_S3_175C)
        list(APPEND srcs "boards/board_waveshare_s3_175c.c")
    elseif(CONFIG_MUSE_BOARD_WAVESHARE_S3_LCD_35)
        list(APPEND srcs "boards/board_waveshare_s3_lcd_35.c")
    endif()
    if(CONFIG_MUSE_VIDEO)
        list(APPEND srcs "muse_video.c")
    endif()
endif()
EOF

    cat > "${mock_esp32}/components/muse/idf_component.yml" <<'EOF'
dependencies:
  idf:
    version: ">=5.5"
  espressif/esp_lvgl_adapter:
    version: "0.6.4"
    rules:
      - if: "$CONFIG{MUSE_BOARD_ID} in [\"aipi\", \"espressif_box_3\", \"waveshare_s3_lcd_35\"]"
EOF

    cat > "${mock_esp32}/tools/muse/board.sh" <<'EOF'
#!/bin/bash
set -uo pipefail
cmd=${1:?build|flash}; board=${2:?k10|box3|s3lcd35}
case $board in
    box3)    profile=espressif-box-3;      target=esp32s3 ;;
    s3lcd35) profile=waveshare-s3-lcd-35;  target=esp32s3 ;;
    *) echo "unknown board $board"; exit 2 ;;
esac
echo "$cmd $profile $target"
EOF
    chmod +x "${mock_esp32}/tools/muse/board.sh"

    cat > "${mock_esp32}/tools/muse/ports.py" <<'EOF'
USJ = (0x303A, 0x1001)
USB = {
    "box3": USJ,
    "s3lcd35": USJ,
}
COMMANDS = ("box3", "s3lcd35")
EOF

    # First pass (root path)
    "$0" "${mock_root}" >/dev/null

    local snapshot_dir="${tmp_mock}/pass1"
    mkdir -p "${snapshot_dir}"
    cp "${mock_esp32}/components/muse/Kconfig" "${snapshot_dir}/Kconfig"
    cp "${mock_esp32}/components/muse/CMakeLists.txt" "${snapshot_dir}/CMakeLists.txt"
    cp "${mock_esp32}/components/muse/idf_component.yml" "${snapshot_dir}/idf_component.yml"
    cp "${mock_esp32}/tools/muse/board.sh" "${snapshot_dir}/board.sh"
    cp "${mock_esp32}/tools/muse/ports.py" "${snapshot_dir}/ports.py"

    # Second pass (direct esp32/ path) to prove idempotency
    "$0" "${mock_esp32}" >/dev/null

    python3 - "${mock_esp32}" "${snapshot_dir}" <<'PY'
import filecmp
import subprocess
import sys
from pathlib import Path

esp32 = Path(sys.argv[1])
snap = Path(sys.argv[2])

expected_files = [
    esp32 / "components/muse/boards/board_opengnd_sku01.c",
    esp32 / "devices/sdkconfig.muse-opengnd-sku01",
    esp32 / "devices/guides/opengnd-sku01.md",
    esp32 / "partitions_opengnd_sku01.csv",
]
for f in expected_files:
    if not f.is_file():
        raise SystemExit(f"Missing installed file: {f}")

kconfig = (esp32 / "components/muse/Kconfig").read_text(encoding="utf-8")
assert kconfig.count("config MUSE_BOARD_OPENGND_SKU01") == 1
assert kconfig.count('default "opengnd_sku01" if MUSE_BOARD_OPENGND_SKU01') == 1

cmake = (esp32 / "components/muse/CMakeLists.txt").read_text(encoding="utf-8")
assert cmake.count("elseif(CONFIG_MUSE_BOARD_OPENGND_SKU01)") == 1
assert cmake.count('list(APPEND srcs "boards/board_opengnd_sku01.c")') == 1

yml = (esp32 / "components/muse/idf_component.yml").read_text(encoding="utf-8")
assert yml.count("opengnd_sku01") == 1

board_sh = (esp32 / "tools/muse/board.sh").read_text(encoding="utf-8")
assert board_sh.count("opengnd-sku01) profile=opengnd-sku01; target=esp32s3 ;;") == 1
assert "|opengnd-sku01}" in board_sh

ports_py = (esp32 / "tools/muse/ports.py").read_text(encoding="utf-8")
assert ports_py.count('"opengnd-sku01": USJ') == 1
assert ports_py.count('"opengnd-sku01"') == 2

for name in ("Kconfig", "CMakeLists.txt", "idf_component.yml", "board.sh", "ports.py"):
    rel_map = {
        "Kconfig": esp32 / "components/muse/Kconfig",
        "CMakeLists.txt": esp32 / "components/muse/CMakeLists.txt",
        "idf_component.yml": esp32 / "components/muse/idf_component.yml",
        "board.sh": esp32 / "tools/muse/board.sh",
        "ports.py": esp32 / "tools/muse/ports.py",
    }
    if not filecmp.cmp(snap / name, rel_map[name], shallow=False):
        raise SystemExit(f"Idempotency check failed on second run for {name}")

subprocess.run(["bash", "-n", str(esp32 / "tools/muse/board.sh")], check=True)
res = subprocess.run([str(esp32 / "tools/muse/board.sh"), "build", "opengnd-sku01"],
                     capture_output=True, text=True, check=True)
assert res.stdout.strip() == "build opengnd-sku01 esp32s3", res.stdout
subprocess.run(["python3", "-m", "py_compile", str(esp32 / "tools/muse/ports.py")], check=True)
PY

    echo "[selftest] PASS 4/4: Mock upstream tree patched & idempotent re-run verified (exit 0)"
}

install_board() {
    local target="$1"
    local esp32_dir
    if ! esp32_dir="$(resolve_esp32_dir "${target}")"; then
        echo "Error: '${target}' is not a facebookincubator/muse-gadget-sdk checkout (missing esp32/components/muse/muse_board.h)." >&2
        exit 1
    fi

    patch_upstream_tree "${esp32_dir}"

    echo "[install] Installed OpenGND SKU-01 Muse BSP into: ${esp32_dir}"
    echo "  - components/muse/boards/board_opengnd_sku01.c"
    echo "  - devices/sdkconfig.muse-opengnd-sku01"
    echo "  - devices/guides/opengnd-sku01.md"
    echo "  - partitions_opengnd_sku01.csv (0x10000 offset, preserves fctry @ 0x11000)"
    echo "  - Patched: Kconfig, CMakeLists.txt, idf_component.yml, tools/muse/board.sh, tools/muse/ports.py"
    echo ""
    echo "[next] Build with ESP-IDF v6.0.3:"
    echo "  cd ${esp32_dir}"
    echo "  tools/muse/board.sh build opengnd-sku01"
}

if [[ $# -eq 0 ]]; then
    usage
    exit 1
fi

case "$1" in
    --selftest)
        run_selftest
        ;;
    -h|--help)
        usage
        ;;
    *)
        install_board "$1"
        ;;
esac
