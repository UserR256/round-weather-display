## Unreleased

- Strava page: swipe up from the clock for your year total (running, cycling
  or swimming) with a goal ring, activity count and moving time, and your
  latest activity with its route. Connected on the new **Strava** tab of the
  web page with your own Strava API app; the clock refreshes every 30 minutes.

- Raspberry Pi: now runs the same clock as the ESP32-P4 (C + LVGL), built for
  Linux in `targets/linux`. The Pi gets everything the ESP32-P4 has: alarm,
  internet radio, the web page with Messages / Settings / Radio tabs, and
  English or Dutch. It draws straight to the screen (no desktop needed) and
  starts at boot through a systemd service.
- Removed the Electron version (`targets/pi`).
- New `setup.sh` for the Pi: installs, builds and starts the clock; all
  settings are made on the clock or its web page.

Fix: prevent weekly Sunday freeze by adding request timeouts and serving last-known-good weather data.
