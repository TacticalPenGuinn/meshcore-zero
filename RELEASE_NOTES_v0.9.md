# Meshcore Zero v0.9

Survive battery-only start without GPIO 5V already on, plus a clear radio check with Retry.

## Highlights

- **No more `furi_check` reboot** when starting on battery with GPIO 5V off and Flipper USB unplugged. The app enables 5V via the power service, waits for settle, re-disables expansion detection (SD remount can re-arm it), then claims USART.
- **Radio not found → Retry.** After several failed connect attempts the screen shows “Radio not found / Check 5V / wiring” with OK **Retry**, instead of connecting forever.
- **Offline breadcrumbs.** Startup steps are appended to `/ext/apps_data/meshcore_zero/boot.log` so a battery-only crash can be diagnosed without live USB logs.
- Soft-fail screens if GPIO 5V cannot come up or the serial port is busy. 5V stays requested on exit so the radio keeps running for the phone.

## Install

1. Download `meshcore_zero-v0.9.fap` (or `meshcore_zero-latest.fap` from the rolling release).
2. Copy to `SD:/apps/GPIO/` or install with qFlipper.
3. Start **Meshcore Zero** from the GPIO apps menu.

## Built with

- Official Flipper firmware 1.5.1, release SDK, API 88.2, target f7.
