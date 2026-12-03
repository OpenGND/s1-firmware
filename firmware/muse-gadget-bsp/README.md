# OpenGND S1 (`SKU-01`) · Muse Gadget SDK Community BSP (`opengnd-sku01`)

> **Independent Community Board Support for [`facebookincubator/muse-gadget-sdk`](https://github.com/facebookincubator/muse-gadget-sdk) (`Apache-2.0` · `v1.2.0` Power Standard — no Meta endorsement)**  
> **Hardware Carrier**: OpenGND S1 (`SKU-01` · `ESP32-S3-WROOM-1U-N16R8`)  
> **Memory & Layout**: `16 MB QIO Flash` · `8 MB Octal PSRAM @ 80 MHz` · Factory-aligned `0x10000` partition table (`fctry` preserved!)  
> **Distribution Archive**: `opengnd-clock-muse-bsp.tar.gz`

---

## 1. Why OpenGND SKU-01 vs Bare Dev Boards? | 相比裸板的 OpenGND 硬件与防变砖优势

Generic ESP32-S3 dev kits require loose jumper wires, expose bare PCBs, and turn on directly when USB-C is plugged in. Retail **SKU-01** adds a real consumer enclosure, rotary dial, touchscreen, dual-codec hardware acoustic layout, **and a soft-power PMOS gate (`Q1 AO3401A` + `Q3 MMBT3904`)**:

| Capability | Generic / Unhardened Firmware | OpenGND `board_opengnd_sku01.c` BSP |
| :--- | :--- | :--- |
| **`RTC_GPIO7` Soft-Power Latch (`Q1`/`Q3`)** | Drops `VDD_3V3` in microseconds on `USB_SERIAL_JTAG` download reset or panic reboot (`Q1` gate has no delay capacitor!) | **`ESP_SYSTEM_INIT_FN` (prio 120) + `init()`** locks `rtc_gpio_init(GPIO_NUM_7)` + `rtc_gpio_set_level(GPIO_NUM_7, 1)` + `rtc_gpio_hold_en(GPIO_NUM_7)` + `gpio_deep_sleep_hold_en()`; `ognd_pwr_sup` arms 2-stage silicon `WDT_RWDT` (`15s RESET_SYSTEM` -> `+5s RESET_RTC`) + 3-strike `3.25V` UVLO cutoff |
| **USB Flashing Protection** | USB cable resets drop the board offline mid-`esptool` handshake | Pad-held `RTC_GPIO7` keeps `VSYS_4V2` & `VDD_3V3` powered across resets; **`SW3 (GPIO48)` 4s boot-hold or 7s runtime hold** arms `120s WDT_RWDT RESET_RTC` anti-drain guard & enters hands-free ROM Download Mode |
| **Clean Software Power-Off** | Can only sleep CPU while peripherals drain battery | **`power_off()`** (or `SW4 >= 4s` / `SW4+SW3 >= 2s`) disarms `RWDT`, waits up to `8s` (+`80ms`) for `GPIO14`/`GPIO18` release, drives `GPIO7=0`, waits `600ms`, and falls back to `ext1` deep-sleep wake on `GPIO14`/`GPIO18` when USB-C is attached |
| **Partition Preservation** | Stock `partitions_muse.csv` overwrites `fctry` (`0x11000`) | Uses `partitions_opengnd_sku01.csv` (`0x10000` table, `7,488 KB` `ota_0`/`ota_1`), keeping `fctry` & `ft_state` intact for lossless factory or WebOTA cross-flashing |
| **Teardown-Free Self-Flashing** | Requires opening case to hold internal `SW1 (IO0)` | Flash wirelessly via **`http://opengnd-clock.local/update`** (WebOTA) from any OpenGND firmware, or hands-free over Type-C (`WebSerial` / `esptool.py`) |

---

## 2. SDK Token, Build & Teardown-Free Flashing | SDK Token 申领、编译与免拆机烧录

### Step 1 — Verify Schematic Pin Parity & Idempotent Patcher Locally
```bash
bash firmware/muse-gadget-bsp/install_to_muse_gadget.sh --selftest
```

### Step 2 — Clone Upstream `muse-gadget-sdk` & Install OpenGND BSP
Upstream requires **ESP-IDF v6.0.3** (`~/esp/esp-idf-v6/export.sh`):
```bash
git clone https://github.com/facebookincubator/muse-gadget-sdk.git
bash /path/to/sku-01-clock-esp32/firmware/muse-gadget-bsp/install_to_muse_gadget.sh ./muse-gadget-sdk
```

The installer copies `board_opengnd_sku01.c`, `sdkconfig.muse-opengnd-sku01`, `opengnd-sku01.md`, and `partitions_opengnd_sku01.csv`, and idempotently patches `components/muse/Kconfig`, `components/muse/CMakeLists.txt`, `components/muse/idf_component.yml`, `tools/muse/board.sh`, and `tools/muse/ports.py`.

### Step 3 — Claim Your Muse Gadgets SDK Token (`gadgets.muse.ai`)
1. Sign in at **`https://gadgets.muse.ai/settings/sdk-tokens`** (**Account → SDK tokens**) and generate a token (`mgst_...`, 48 characters).
2. **Never commit your token** into `sdkconfig.muse-opengnd-sku01` or any tracked file. Choose either method:
   - **Build-time (`menuconfig`)**: saved only inside the gitignored `build-muse-opengnd-sku01/sdkconfig`:
     ```bash
     cd muse-gadget-sdk/esp32
     . ~/esp/esp-idf-v6/export.sh
     idf.py -B build-muse-opengnd-sku01 -DIDF_TARGET=esp32s3 \
            -DSDKCONFIG=build-muse-opengnd-sku01/sdkconfig \
            "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-opengnd-sku01" \
            menuconfig
     # Open: ESP32 Device SDK -> Muse Gadgets SDK token -> paste mgst_... -> Save & Exit
     ```
   - **Post-flash serial console**: build without a token, flash, then send `>sdk_token=mgst_YOUR_TOKEN` over USB serial (`@sdk_token ok`).

### Step 4 — Build Firmware
```bash
cd muse-gadget-sdk/esp32
tools/muse/board.sh build opengnd-sku01
# Output app binary: build-muse-opengnd-sku01/muse-gadget.bin
```

### Step 5 — Flash Without Disassembly (`WebOTA` or Hands-Free USB)
- **Option A — Wireless WebOTA (when running any OpenGND firmware)**:
  Upload `build-muse-opengnd-sku01/muse-gadget.bin` at **`http://opengnd-clock.local/update`** or via `curl`:
  ```bash
  curl -X POST --data-binary @build-muse-opengnd-sku01/muse-gadget.bin \
       -H "Content-Type: application/octet-stream" \
       http://opengnd-clock.local/update
  ```
- **Option B — Hands-Free USB `esptool` / `WebSerial` (`0x10000` + `0x40000`)**:
  1. Trigger ROM USB Download Mode without opening the shell:
     - Run `curl -X POST http://opengnd-clock.local/api/system/usb-download` (from any OpenGND firmware), **or**
     - From power-off, hold **`SW3` (Return, `GPIO48`) >= 4 seconds** while pressing the **top knob (`GPIO14`)** or **Settings (`SW4 GPIO18`)**.
  2. Flash with `tools/muse/board.sh flash opengnd-sku01` or explicit `esptool.py` offsets:
     ```bash
     python -m esptool --chip esp32s3 --before no_reset --after hard_reset write-flash \
       0x00000 build-muse-opengnd-sku01/bootloader/bootloader.bin \
       0x10000 build-muse-opengnd-sku01/partition_table/partition-table.bin \
       0x35000 build-muse-opengnd-sku01/ota_data_initial.bin \
       0x40000 build-muse-opengnd-sku01/muse-gadget.bin
     ```
  > *(If Flash was previously wiped blank, keep holding down Knob Push `GPIO14` or Settings `GPIO18` continuously while flashing so hardware OR-gate `D4` holds `Q1` ON until the new firmware boots and latches `GPIO7`.)*

---

## 3. BLE Pairing & Physical Controls | 蓝牙配对与实体按键

1. On boot, the `2.4"` IPS display shows **`MuseGadget-XXXXXX`**.
2. Open the **Muse app** on iOS/Android (**Developer mode** / Add Gadget) and select `MuseGadget-XXXXXX`.
3. Enter the 6-digit BLE passkey if shown, configure your Wi-Fi network, and **press the top rotary knob (`GPIO14`)** when prompted to confirm pairing.
4. Daily operation:
   - **Top Knob Push (`GPIO14`)**: Hold to speak a voice note, release to send; wakes screen; powers clock back on from off.
   - **Top Rotary Dial (`GPIO47/21`)**: Turn to adjust speaker volume (`±5%` per detent).
   - **Settings Key (`SW4 GPIO18`)**: Short press = sleep/wake screen; double press = toggle BLE phone setup; hold `1.5s` = clean soft power-off.
   - **Return Key (`SW3 GPIO48`)**: Short press = mute/unmute speaker; hold `>= 4s` at power-on = hands-free USB Download Mode.
   - **CST226SE Touchscreen (`0x5A`)**: Swipe left for Settings (Wi-Fi, Bluetooth, Sound, Sleep, Battery, Power off); vertical drag on face for volume; tap to wake.

---

## 4. Verified Hardware Pinout (`hardware/board_pins.h`)

| Subsystem | Pin / Interface | Value |
| :--- | :--- | :--- |
| **Power Hold Latch** | `PWR_Control` (`Q3`/`Q1`) | `GPIO_NUM_7` (`RTC_GPIO7`, pad-held HIGH) |
| **Shared I2C1** | `SDA` / `SCL` (`100 kHz`) | `GPIO_NUM_2` / `GPIO_NUM_1` |
| **Display (`NV3031A`)** | `SPI3_HOST` (`80 MHz`, `320x240`) | `MOSI=13, SCLK=10, CS=12, DC=11, RST=9, TE=3, BL=8` |
| **Touch (`CST226SE`)** | I2C1 (`0x5A`) + IRQ + Shared RST | `INT=46, RST=9` (`SWAP_XY=1, MIRROR_X=0, MIRROR_Y=1`) |
| **Audio (`ES8311` + `ES7210`)** | `I2S_NUM_1` (`16 kHz`) + PA | `MCLK=42, BCLK=40, WS=39, DOUT=41, DIN=38, PA=45` |
| **Controls & Encoder** | Knob / `SW4` / `SW3` / Enc A & B | `14 / 18 / 48 / 47 / 21` |
| **Battery & Charger** | `VBAT` 4:1 ADC / `CHRG_STAT` | `GPIO_NUM_5` (`ADC1_CH4`) / `GPIO_NUM_6` (Active-Low) |
