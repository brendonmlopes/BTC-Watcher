# ESP32 Bitcoin OLED Watcher

Shows four rotating screens on 128x64 I2C OLED:

- BTC price in USD
- wallet balance in BTC
- wallet balance in USD
- BTC price graph built locally from 1-minute samples, scaling up to a rolling 24-hour view

## Wiring

Common ESP32 DevKit V1 pins:

- `OLED VCC -> 3V3`
- `OLED GND -> GND`
- `OLED SDA -> GPIO 21`
- `OLED SCL -> GPIO 22`

OLED I2C address in code: `0x3C`

## Setup

1. Copy `include/config.example.h` to `include/config.h`
2. Set Wi-Fi SSID/password
3. Set `BTC_ADDRESS` to wallet address you want to watch
4. Build and flash with PlatformIO

## Data sources

- Price: Coinbase spot API
- Balance: mempool.space address API

## Rotation

- Screen changes every `6` seconds
- Data refresh every `60` seconds
- Graph starts at 1-minute resolution and compresses into a rolling `24h` window as samples accumulate
