# Tier Guard: clip-on electricity tier and credit monitor

CIE 448 IoT Systems Engineering, Fall 2026 (Dr Mohamed Farouk). Team NN: Amira Sherif (202300076), Youssef Othman (202300997), Matthew Nader (202300103), Omar Ali (202301065).

Tier Guard counts the pulse LED of an Egyptian electricity meter and tells the household its tier, the days left before the next tier, the daily limit that keeps the current tier and, for prepaid card meters, when the credit will run out.

**This version (tag `g2-demo`) is the G2 connected prototype.** Here is the full data path:

```
red LED (meter simulator) -> LDR + LM393 -> STM32F401 -> UART -> NodeMCU (ESP8266)
   -> Wi-Fi -> MQTT 3.1.1 over TLS (8883) -> EMQX Cloud Serverless -> Python backend (laptop console)
commands travel back the same way
```

The architecture is in [`docs/architecture.pdf`](docs/architecture.pdf) and the wiring in [`docs/wiring_schematic.pdf`](docs/wiring_schematic.pdf).

## Repository layout

| Path | Contents |
|---|---|
| `firmware/stm32_f401/Core/Inc/tierguard.h`, `Core/Src/tierguard.c` | STM32 application: pulse counting, RTC time, backup registers and flash checkpoint, power calculation, 128-report buffer with retransmission, UART protocol, commands, bench test generator |
| `firmware/esp8266/tierguard_esp/` | NodeMCU bridge: UART ↔ MQTT/TLS, JSON, SNTP time. `secrets.example.h` is the settings template |
| `firmware/esp8266/tierguard_link_test/` | stand-alone sketch to test sensor → STM32 → NodeMCU over UART only (no Wi-Fi) |
| `backend/tierguard_backend.py` | receives MQTT, stores in SQLite and `telemetry_log.csv`, tariff and alerts, console commands (Telegram optional) |
| `backend/tariff.py` | tariff engine (Aug 2026 residential tiers); run alone for a self-check |
| `backend/config.example.py` | backend settings template |
| `docs/` | architecture and wiring figures, test evidence (`docs/evidence/`) |

## Hardware

STM32F401CCU6 "Black Pill", ST-LINK V2, NodeMCU ESP8266 (CP2102), GL5539 LDR, LM393, 10 kΩ trimmer, resistors (3 × 10 k in series at the comparator input, 2 × 1 M in parallel for hysteresis, 100 k, 10 k, 1 k, 330 Ω), 100 nF × 2, 10 µF, red and green LEDs, 2 push buttons, breadboard. The full pin list is in the schematic.

The main connections are:

| From | To | Through |
|---|---|---|
| LM393 pin 1 | F401 A0 | 10 k pull-up to 3V3 |
| F401 B0 | red LED → GND (aimed at the LDR, taped) | 330 Ω |
| F401 B1 | green LED → GND | 330 Ω |
| F401 B12 / B13 | GND | push buttons |
| F401 A9 (TX) | NodeMCU D5 | 1 kΩ |
| NodeMCU D6 | F401 A10 (RX) | wire |
| NodeMCU VIN | F401 A1 | 10 k / 10 k divider |
| F401 A4 | GND | 100 kΩ |
| F401 G | NodeMCU G | wire (do **not** join the two 3V3 pins) |

## Setup and run

### 1. STM32 firmware (STM32CubeIDE 2.2.0 + STM32CubeMX)
1. Create a CubeMX project for **STM32F401CCUx**:
   - SYS: Serial Wire
   - RCC: LSE crystal
   - IWDG: prescaler 256, reload 4095
   - RTC: clock source on, calendar off, wake-up internal 1 Hz, counter 9, EXTI line 22 interrupt
   - ADC1: IN1, IN4 and Vrefint
   - USART1: 9600 baud, interrupt on
   - GPIO labels: PA0 PULSE_IN (EXTI rising), PB0 TEST_LED, PB1 STATUS_LED, PB12 BTN_TEST, PB13 BTN_REPORT, PC13 BOARD_LED
   - Clock: HSI → PLL 84 MHz
   - Generate with "pair of .c/.h files per peripheral" ticked.
2. Import it into CubeIDE, then copy `tierguard.h` into `Core/Inc` and `tierguard.c` into `Core/Src`.
3. In `main.c`, inside the USER CODE sections, add:
   - `#include "tierguard.h"` in Includes
   - `TG_Init();` in section 2
   - `TG_Loop();` inside the while loop (section 3)
4. Build, then **Run As → STM32 C/C++ Application**. Debugger settings: ST-LINK GDB server, SWD, *Connect under reset*.

Key constants in `tierguard.h`:

| Constant | Value |
|---|---|
| `TG_DEFAULT_C` | 1000 imp/kWh |
| `TG_DEFAULT_INT_S` | 300 s report interval |
| `TG_DEBOUNCE_MS` | 100 ms (needed for the slow LDR; reduce to about 30 ms with a photodiode) |
| `TG_BUF_N` | 128 stored reports |

### 2. NodeMCU bridge (Arduino IDE)
1. **Boards Manager:** install **esp8266** by ESP8266 Community (3.1.x).
2. **Library Manager:** install **MQTT** by Joel Gaehwiler and **ArduinoJson** by Benoit Blanchon (7.x).
3. Copy `secrets.example.h` to `secrets.h`. Fill in the Wi-Fi name and password (2.4 GHz) and the `tg-01` password. The broker address and the CA certificate (DigiCert Global Root G2) are already in the file.
4. Choose **Board** NodeMCU 1.0 (ESP-12E Module) and the CP210x port, then **Upload**. If the upload fails, unplug D5/D6 during the upload.
5. Open Serial Monitor at 115200 baud and check for `MQTT connecting... ok`.

### 3. Broker (EMQX Cloud Serverless)
1. Create a free Serverless deployment (spend limit 0).
2. Under Access Control → Authentication, add three users: `tg-01` (node), `backend`, `laptop` (MQTT Explorer).
3. Use port 8883 (MQTT over TLS).

### 4. Backend (Python 3.12)
```
cd backend
pip install -r requirements.txt
copy config.example.py config.py      (Linux/macOS: cp)
# edit config.py: MQTT_PASS for user "backend"; leave TELEGRAM_TOKEN = "" for console mode
python tierguard_backend.py
```
The output should show `MQTT connected: Success`. Every report then prints one `telemetry ...` line and is added to `telemetry_log.csv`.

## Commands (type in the backend window; in Telegram the same commands start with `/`)

| Command | What it does |
|---|---|
| `now` | the node sends a fresh report; prints the time taken and the status |
| `status` | kWh this cycle, tier, days to the next tier, daily limit, power now, credit or bill |
| `test N` | red LED makes exactly N flashes at 2 per second (1 to 100000) |
| `interval N` | report interval in seconds (60 to 3600) |
| `setc N` | meter constant, imp/kWh (100 to 20000) |
| `stats` | reports received, missing reports, pulse counter, mean and max latency |
| `meter prepaid` / `meter postpaid`, `readday D` | meter type and post-paid reading day |
| `balance X`, `recharge X` | prepaid credit in EGP |
| `sync K` | set this month's kWh to the meter display |
| `night`, `help` | night base-load history, command list |

### Reading a telemetry line
```
telemetry seq=19 cnt=1898 E=46.985 kWh p_avg=10551 W p_inst=224 W latency=2 s flags=0
```

| Field | Meaning |
|---|---|
| `seq` | report number |
| `cnt` | cumulative pulses on the node |
| `E` | kWh this billing cycle |
| `p_avg` | average power since the previous report |
| `p_inst` | power from the last pulse gap |
| `latency` | seconds from node to backend |
| `flags` | status bits: 1 on battery, 2 boot, 4 watchdog reset, 8 buffer overflow, 16 test running, 32 restored from flash, 64 no valid time |

## Data contract (summary)
UART is 9600 8N1 with ASCII frames `$<body>*<CRC16>\n` (CRC-16/CCITT-FALSE over the body):

| Frame | Direction | Meaning |
|---|---|---|
| `$T,seq,ts,cnt,c,p_avg,p_inst,bat_mv,flags` | STM32 → NodeMCU | report |
| `$A,seq,epoch` | NodeMCU → STM32 | broker PUBACK received, plus time |
| `$C,id,op,val` | NodeMCU → STM32 | command; op R report, X test, I interval, C constant |
| `$K,id,ok` | STM32 → NodeMCU | command applied |

MQTT topics:

| Topic | Contents |
|---|---|
| `tg/<dev>/telemetry` | QoS 1 JSON: `v, dev, seq, ts, cnt, c, p_avg, p_inst, bat_mv, flags, rssi` |
| `tg/<dev>/cmd` | QoS 1, persistent session: `{"id":..,"op":"report_now"|"test"|"set",...}` |
| `tg/<dev>/ack` | command acknowledgement |
| `tg/<dev>/status` | retained, with a Last Will marking the node offline |

Energy = `cnt / c`, so a lost or repeated message never loses energy. The backend ignores repeated copies and detects node restarts.

## G2 measured checks
Measured on the bench on 27–28 Nov 2026 (report interval 60 s, phone hotspot); screenshots and `telemetry_log.csv` are in `docs/evidence/`.

| Test | Requirement | Result |
|---|---|---|
| T-A | counting | 1000 of 1000 |
| T-B | 32-min Wi-Fi outage | 0 lost pulses, 0 lost reports, 33 buffered reports delivered |
| T-C | `now` × 31 | 95th percentile 1.51 s |
| T-D | `status` | 1 ms |
| T-E | 1 h, 7200 flashes | 7211 counted (+0.15%), all 69 reports received |
| T-F | tariff | ≤ 0.41 EGP deviation |

## Reused components
- STM32 HAL and CubeMX-generated start-up code (ST)
- Arduino ESP8266 core with BearSSL
- `MQTT` (Joel Gaehwiler) and `ArduinoJson` (Benoit Blanchon)
- Python `paho-mqtt`, `requests`, `certifi`, `tzdata`
- EMQX Cloud (broker) and MQTT Explorer (inspection)

Written for this course: `tierguard.c/.h`, the UART protocol, both ESP8266 sketches, `tierguard_backend.py` and `tariff.py`.

## Contributions

| Member | Work | Tests run |
|---|---|---|
| Amira Sherif | STM32 application firmware (`tierguard.c/.h`: counting, RTC and backup registers, buffering, UART protocol, commands); Python backend (`tierguard_backend.py`: ingest, storage, analytics, console) | T-A, T-B, T-E |
| Youssef Othman | NodeMCU bridge (`tierguard_esp.ino`: Wi-Fi, MQTT over TLS, JSON, acks, command path); `secrets.h` | T-C |
| Omar Ali | EMQX Cloud set-up (broker, client users, TLS certificate); backend configuration (`config.py`); tariff engine (`tariff.py`) | T-F |
| Matthew Nader | STM32 CubeMX/CubeIDE configuration (clock, RTC, ADC, UART, GPIO, IWDG); flashing and ST-LINK/F401 bring-up | T-D |
| All | hardware wiring, sensor calibration and integration | |

## AI assistance
Claude (Anthropic) was used to draft code, guide debugging and draft the documentation. The team built and wired the hardware, ran all tests and verified every number against the logs in `docs/evidence/`.

## Known limits (G2)
- The LDR is slow and sensitive to shielding: counting is capped at about 10 Hz by the 100 ms debounce, and the 1 h run counted 11 extra in 7200. A photodiode is planned for G3.
- The battery stage is not built, so mains-cut behaviour is untested.
- After a complete power loss the report number restarts; the backend handles it.
- The user interface is the console; Telegram is planned for G3.
