#!/usr/bin/env bash
set -euo pipefail
if [[ "$EUID" -ne 0 ]]; then exec sudo -n -- "$0" "$@"; fi
[[ "$#" -eq 5 ]] || { printf '%s\n' 'Нужны каталог интерфейса, ядро, запуск ядра, скрипт ярлыка и файл приложения'; exit 2; }
station_gui="$(readlink -f "$1")"
station_core="$(readlink -f "$2")"
[[ -f "$station_gui/main.cjs" && -x "$station_gui/node_modules/electron/dist/electron" && -x "$station_core/libexec/de-station" && -f "$3" && -f "$4" && -f "$5" ]] || exit 2
if ! command -v udisksctl >/dev/null; then
  if command -v apt-get >/dev/null; then
    apt-get update
    apt-get install -y --no-install-recommends udisks2
  elif command -v dnf >/dev/null; then
    dnf install -y --setopt=install_weak_deps=False udisks2
  else printf '%s\n' 'Для подключения USB-флешек нужен UDisks2'; exit 2;
  fi
fi
station_prefix=/opt/station-processing
station_release="$station_prefix/releases/$(date -u +%Y%m%dT%H%M%S)-$$"
mkdir -p "$station_release/desktop" "$station_release/core" /usr/local/bin /usr/local/libexec /usr/share/applications /etc/xdg/autostart
cp -a --reflink=auto "$station_gui/." "$station_release/desktop/"
cp -a --reflink=auto "$station_core/." "$station_release/core/"
[[ -x "$station_release/core/libexec/station-vault" ]] || { printf '%s\n' 'Не собран защищённый компонент токенов'; exit 2; }
install -d /etc/systemd/user /etc/systemd/system/user@.service.d
install -m 644 "$station_gui/station-vault.service" /etc/systemd/user/de-station-vault@.service
printf '[Service]\nLimitMEMLOCK=1073741824\n' > /etc/systemd/system/user@.service.d/de-station-memory.conf
systemctl daemon-reload
while read -r station_manager; do
  station_pid="$(systemctl show "$station_manager" --property=MainPID --value)"
  if [[ "$station_pid" -gt 0 ]]; then prlimit --pid "$station_pid" --memlock=1073741824:1073741824; fi
done < <(systemctl list-units 'user@*.service' --state=running --no-legend --plain | awk '{print $1}')
ln -s . "$station_release/core/current"
sed "s|^station_prefix=.*|station_prefix=$station_release/core|" "$3" > "$station_release/core-launcher"
chmod 755 "$station_release/core-launcher"
chown -R root:root "$station_release"
chmod -R a+rX "$station_release"
if [[ -f "$station_release/desktop/node_modules/electron/dist/chrome-sandbox" ]]; then chmod 4755 "$station_release/desktop/node_modules/electron/dist/chrome-sandbox"; fi
if [[ -L "$station_prefix/current" ]]; then
  ln -s "$(readlink -f "$station_prefix/current")" "$station_prefix/.previous-$$"
  mv -Tf "$station_prefix/.previous-$$" "$station_prefix/previous"
fi
ln -s "$station_release" "$station_prefix/.current-$$"
mv -Tf "$station_prefix/.current-$$" "$station_prefix/current"
cat > /usr/local/bin/.station-processing-$$ <<'LAUNCHER'
#!/usr/bin/env bash
set -euo pipefail
station_release="$(readlink -f /opt/station-processing/current)"
export DE_CORE="$station_release/core-launcher"
export DE_DATA="$station_release/core/share/de-station"
exec "$station_release/desktop/node_modules/electron/dist/electron" "$station_release/desktop" --ozone-platform=x11 --class=station-processing "$@"
LAUNCHER
chmod 755 /usr/local/bin/.station-processing-$$
mv -f /usr/local/bin/.station-processing-$$ /usr/local/bin/station-processing
install -m 755 "$4" /usr/local/libexec/station-processing-shortcut
install -m 644 "$5" /usr/share/applications/station-processing.desktop
cat > /etc/xdg/autostart/station-processing-shortcut.desktop <<'AUTOSTART'
[Desktop Entry]
Type=Application
Name=Ярлык станции обработки
Exec=/usr/local/libexec/station-processing-shortcut
NoDisplay=true
X-GNOME-Autostart-enabled=true
AUTOSTART
station_uid_min="$(awk '$1 == "UID_MIN" { print $2; exit }' /etc/login.defs)"
station_uid_min="${station_uid_min:-1000}"
while IFS=: read -r station_user station_password station_uid station_gid station_gecos station_userdir station_shell; do
  [[ "$station_uid" -ge "$station_uid_min" && "$station_uid" -lt 65534 && -d "$station_userdir" ]] || continue
  [[ "$station_shell" != */nologin && "$station_shell" != */false ]] || continue
  runuser -u "$station_user" -- env XDG_RUNTIME_DIR="/run/user/$station_uid" DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$station_uid/bus" /usr/local/libexec/station-processing-shortcut
done < <(getent passwd)
if [[ -f /etc/hp/hplip.conf ]] && grep -qx '\[de-station\]' /etc/hp/hplip.conf; then
  printf '[hplip]\nversion=3.25.2\n[dirs]\nhome=%s/current/core/share/de-station/hplip\nrun=/var/run\n[de-station]\nmanaged=true\n' "$station_prefix" > /etc/hp/hplip.conf
fi
if command -v update-desktop-database >/dev/null; then update-desktop-database /usr/share/applications; fi
printf 'Установлено для пользователей компьютера: %s\n' "$station_prefix/current"
