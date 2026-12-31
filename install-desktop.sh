#!/usr/bin/env bash
set -euo pipefail
station_source="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
station_prefix="${XDG_DATA_HOME:-$HOME/.local/share}/de-station-desktop"
install_shared() {
  if [[ "${DE_INSTALL_SYSTEM:-1}" == 1 ]]; then
    "$station_source/install-system.sh" "$1" "${DE_INSTALLED_CORE:-$HOME/.local/share/de-station/current}" "$HOME/.local/bin/de-station" "$station_source/desktop-shortcut.sh" "$station_source/desktop/station-processing.desktop"
  fi
}
if [[ "${1:-}" == --rollback ]]; then
  [[ -L "$station_prefix/previous" ]] || { printf '%s\n' 'Предыдущая версия интерфейса не найдена'; exit 1; }
  station_current="$(readlink -f "$station_prefix/current")"
  station_previous="$(readlink -f "$station_prefix/previous")"
  ln -s "$station_previous" "$station_prefix/.current-$$"
  mv -Tf "$station_prefix/.current-$$" "$station_prefix/current"
  ln -s "$station_current" "$station_prefix/.previous-$$"
  mv -Tf "$station_prefix/.previous-$$" "$station_prefix/previous"
  install_shared "$station_previous"
  exit 0
fi
station_node="${DE_NODE:-$(command -v node || true)}"
station_npm="${DE_NPM:-$(command -v npm || true)}"
[[ -x "$station_node" && -n "$station_npm" ]] || { printf '%s\n' 'Для установки нужны Node.js 22 или новее и npm. Можно задать DE_NODE и DE_NPM.'; exit 1; }
export PATH="$(dirname "$station_node"):$PATH"
cd "$station_source/desktop"
"$station_npm" ci --ignore-scripts --include=dev --no-fund --no-audit
"$station_node" node_modules/electron/install.js
"$station_node" --test test/*.test.cjs
[[ -x node_modules/electron/dist/electron ]] || { printf '%s\n' 'Не найден Electron'; exit 1; }
station_release="$station_prefix/versions/$(date -u +%Y%m%dT%H%M%S)-$$"
mkdir -p "$station_release" "$HOME/.local/bin"
cp -a main.cjs controller.cjs vault.cjs model.cjs preload.cjs pdf.cjs pdf-worker.cjs preview.cjs renderer.js style.css index.html station-vault.service assets package.json package-lock.json node_modules "$station_release/"
if [[ -L "$station_prefix/current" ]]; then
  ln -s "$(readlink -f "$station_prefix/current")" "$station_prefix/.previous-$$"
  mv -Tf "$station_prefix/.previous-$$" "$station_prefix/previous"
fi
ln -s "$station_release" "$station_prefix/.current-$$"
mv -Tf "$station_prefix/.current-$$" "$station_prefix/current"
{
  printf '%s\n' '#!/usr/bin/env bash' 'set -euo pipefail'
  printf 'station_prefix=%q\n' "$station_prefix"
  cat <<'LAUNCHER'
station_release="$(readlink -f "$station_prefix/current")"
exec "$station_release/node_modules/electron/dist/electron" "$station_release" --ozone-platform=x11 "$@"
LAUNCHER
} > "$HOME/.local/bin/.de-station-gui-$$"
chmod 755 "$HOME/.local/bin/.de-station-gui-$$"
mv -f "$HOME/.local/bin/.de-station-gui-$$" "$HOME/.local/bin/de-station-gui"
printf '%s\n' 'Установлено. Запуск: de-station-gui'
install_shared "$station_release"
