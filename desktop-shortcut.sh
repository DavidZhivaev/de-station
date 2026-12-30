#!/usr/bin/env bash
set -euo pipefail
station_entry=/usr/share/applications/station-processing.desktop
[[ -r "$station_entry" ]] || exit 0
station_desktop="$(xdg-user-dir DESKTOP 2>/dev/null || true)"
if [[ -z "$station_desktop" || "$station_desktop" == "$HOME" || "$station_desktop" == "$HOME/" ]]; then station_desktop="$HOME/Desktop"; fi
mkdir -p "$station_desktop"
station_link="$station_desktop/Станция обработки.desktop"
for station_old in "$station_desktop"/*.desktop; do
  [[ -f "$station_old" || -L "$station_old" ]] || continue
  if [[ "$station_old" != "$station_link" ]] && grep -Eq '^X-Station-Processing=true$|^Exec=.*(/de-station-gui|/station-processing)( |$)|^Name=Станция обработки$' "$station_old"; then rm -f -- "$station_old"; fi
done
if [[ -L "$station_link" ]] || ! cmp -s "$station_entry" "$station_link"; then
  rm -f -- "$station_link"
  cp "$station_entry" "$station_link"
fi
chmod 755 "$station_link"
if command -v gio >/dev/null; then gio set "$station_link" metadata::trusted true 2>/dev/null || true; fi
