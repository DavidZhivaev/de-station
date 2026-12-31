#!/usr/bin/env bash
set -euo pipefail
source_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
install_prefix="${XDG_DATA_HOME:-$HOME/.local/share}/de-station"
bin_dir="$HOME/.local/bin"
build_jobs="${DE_BUILD_JOBS:-2}"
rollback=false
while [[ $# -gt 0 ]]; do
  case "$1" in
    --rollback) rollback=true; shift ;;
    --prefix) install_prefix="$2"; shift 2 ;;
    --bin-dir) bin_dir="$2"; shift 2 ;;
    --jobs) build_jobs="$2"; shift 2 ;;
    --help) printf '%s\n' 'install.sh [--prefix каталог] [--bin-dir каталог] [--jobs число] [--rollback]'; exit 0 ;;
    *) printf 'Неизвестный параметр: %s\n' "$1" >&2; exit 2 ;;
  esac
done
if [[ "$rollback" == true ]]; then
  [[ -L "$install_prefix/current" && -L "$install_prefix/previous" ]] || { printf '%s\n' 'Предыдущая версия не найдена.' >&2; exit 1; }
  old_release="$(readlink -f "$install_prefix/current")"
  previous_release="$(readlink -f "$install_prefix/previous")"
  [[ -x "$previous_release/libexec/de-station" ]] || { printf '%s\n' 'Предыдущая версия повреждена.' >&2; exit 1; }
  ln -s "$previous_release" "$install_prefix/.rollback-$$"
  mv -Tf "$install_prefix/.rollback-$$" "$install_prefix/current"
  ln -s "$old_release" "$install_prefix/.previous-$$"
  mv -Tf "$install_prefix/.previous-$$" "$install_prefix/previous"
  printf 'Восстановлена версия: %s\n' "$previous_release"
  exit 0
fi
[[ "$(uname -s)" == Linux && "$(uname -m)" == x86_64 ]] || { printf '%s\n' 'Эта сборка предназначена для Linux x86-64.' >&2; exit 1; }
runtime_glibc="$(getconf GNU_LIBC_VERSION | awk '{print $2}')"
[[ "$(printf '%s\n' 2.33 "$runtime_glibc" | sort -V | head -1)" == 2.33 ]] || { printf '%s\n' 'Комплект библиотек требует glibc 2.33 или новее.' >&2; exit 1; }
[[ "$build_jobs" =~ ^[1-9][0-9]*$ && "$build_jobs" -le 32 ]] || { printf '%s\n' 'Число потоков должно быть от 1 до 32.' >&2; exit 2; }
run_root() {
  if [[ "$EUID" -eq 0 ]]; then "$@";
  elif command -v sudo >/dev/null; then sudo "$@";
  else printf '%s\n' 'Для установки инструментов или прав USB нужен администратор.' >&2; return 1;
  fi
}
if ! command -v cmake >/dev/null || ! command -v g++ >/dev/null || ! command -v make >/dev/null; then
  printf '%s\n' 'Устанавливаю компилятор и инструменты сборки.'
  if command -v apt-get >/dev/null; then
    run_root apt-get update
    run_root apt-get install -y --no-install-recommends cmake g++ make
  elif command -v dnf >/dev/null; then
    run_root dnf install -y --setopt=install_weak_deps=False cmake gcc-c++ make
  else printf '%s\n' 'Установите CMake 3.20+, g++ с C++20 и make, затем повторите запуск.' >&2; exit 1;
  fi
fi
if [[ ! -f /usr/include/systemd/sd-bus.h ]] || [[ "$(g++ -print-file-name=libargon2.so.1)" == libargon2.so.1 ]]; then
  if command -v apt-get >/dev/null; then
    run_root apt-get update
    run_root apt-get install -y --no-install-recommends libargon2-dev libsystemd-dev
  elif command -v dnf >/dev/null; then
    run_root dnf install -y --setopt=install_weak_deps=False libargon2-devel systemd-devel
  else printf '%s\n' 'Установите библиотеку Argon2 и заголовки systemd, затем повторите запуск.' >&2; exit 1;
  fi
fi
if [[ ! -r /etc/ssl/certs/ca-certificates.crt && ! -r /etc/pki/tls/certs/ca-bundle.crt && ! -r /etc/ssl/ca-bundle.pem ]]; then
  printf '%s\n' 'Устанавливаю системные сертификаты HTTPS.'
  if command -v apt-get >/dev/null; then
    run_root apt-get update
    run_root apt-get install -y --no-install-recommends ca-certificates
  elif command -v dnf >/dev/null; then
    run_root dnf install -y --setopt=install_weak_deps=False ca-certificates
  else printf '%s\n' 'Не найдено системное хранилище сертификатов HTTPS.' >&2; exit 1;
  fi
fi
if [[ ! -x /usr/sbin/cupsd ]] && ! command -v cupsd >/dev/null; then
  printf '%s\n' 'Устанавливаю службу печати.'
  if command -v apt-get >/dev/null; then
    run_root apt-get update
    run_root apt-get install -y --no-install-recommends cups
  elif command -v dnf >/dev/null; then
    run_root dnf install -y --setopt=install_weak_deps=False cups
  else printf '%s\n' 'Не найден пакетный менеджер для службы CUPS.' >&2; exit 1;
  fi
  if [[ -d /run/systemd/system ]]; then run_root systemctl enable --now cups; fi
fi
printf '%s\n' 'Проверяю комплект зависимостей.'
(cd "$source_dir/vendor" && sha256sum -c SHA256SUMS)
build_dir="${DE_BUILD_DIR:-$source_dir/build-install}"
mkdir -p "$build_dir"
build_dir="$(cd "$build_dir" && pwd -P)"
printf '%s\n' 'Собираю станцию.'
cmake -S "$source_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build_dir" --parallel "$build_jobs"
while IFS= read -r dependency; do
  [[ "$dependency" != *'not found'* ]] || { printf 'Не найдена библиотека: %s\n' "$dependency" >&2; exit 1; }
  case "$dependency" in
    *libopencv_*|*libcurl.so*|*libsane.so*|*libzbar.so*|*libpdfium.so*|*libcups.so*|*libcrypto.so*)
      [[ "$dependency" == *"$build_dir/vendor/sdk/lib/"* ]] || { printf 'Библиотека взята вне комплекта: %s\n' "$dependency" >&2; exit 1; } ;;
  esac
done < <(LD_LIBRARY_PATH="$build_dir/vendor/sdk/lib:$build_dir/vendor/sdk/lib/sane" ldd "$build_dir/de-station")
printf '%s\n' 'Проверяю геометрию, коды, распознавание, связывание и сканирование.'
ctest --test-dir "$build_dir" --output-on-failure --parallel "$build_jobs"
mkdir -p "$install_prefix/versions" "$bin_dir"
install_prefix="$(cd "$install_prefix" && pwd -P)"
bin_dir="$(cd "$bin_dir" && pwd -P)"
release_dir="$install_prefix/versions/$(date -u +%Y%m%dT%H%M%S)-$$"
printf '%s\n' 'Устанавливаю программу и библиотеки.'
cmake --install "$build_dir" --prefix "$release_dir" > "$build_dir/install.log"
if [[ -L "$install_prefix/current" ]]; then
  ln -s "$(readlink -f "$install_prefix/current")" "$install_prefix/.previous-$$"
  mv -Tf "$install_prefix/.previous-$$" "$install_prefix/previous"
fi
ln -s "$release_dir" "$install_prefix/.current-$$"
mv -Tf "$install_prefix/.current-$$" "$install_prefix/current"
launcher="$bin_dir/.de-station-$$"
{
  printf '%s\n' '#!/usr/bin/env bash' 'set -euo pipefail'
  printf 'station_prefix=%q\n' "$install_prefix"
  cat <<'LAUNCHER'
station_root="$(readlink -f "$station_prefix/current")"
export DE_DATA="${DE_DATA:-$station_root/share/de-station}"
export LD_LIBRARY_PATH="$station_root/lib/de-station:$station_root/lib/de-station/sane:/usr/lib64/sane:/usr/lib/x86_64-linux-gnu/sane${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
if [[ -z "${SANE_CONFIG_DIR:-}" ]]; then
  station_config="${XDG_STATE_HOME:-$HOME/.local/state}/de-station/sane"
  mkdir -p "$station_config"; chmod 700 "$station_config"
  station_dll="$(mktemp "$station_config/.dll.XXXXXX")"
  { cat "$station_root/share/de-station/sane/dll.conf"; if [[ -r /etc/sane.d/dll.conf ]]; then cat /etc/sane.d/dll.conf; fi; } | awk 'NF && $1 !~ /^#/ && !seen[$1]++ {print $1}' > "$station_dll"
  chmod 600 "$station_dll"; mv -f "$station_dll" "$station_config/dll.conf"
  export SANE_CONFIG_DIR="$station_config:/etc/sane.d:$station_root/share/de-station/sane"
fi
exec "$station_root/libexec/de-station" "$@"
LAUNCHER
} > "$launcher"
chmod 755 "$launcher"
mv -f "$launcher" "$bin_dir/de-station"
if [[ ! -e /lib/udev/rules.d/60-libsane.rules && ! -e /usr/lib/udev/rules.d/60-libsane.rules && ! -e /etc/udev/rules.d/70-de-station.rules ]]; then
  printf '%s\n' 'Добавляю правила доступа к USB-сканерам.'
  if ! getent group scanner >/dev/null; then run_root groupadd --system scanner; fi
  run_root install -m 644 "$build_dir/vendor/sdk/udev/70-de-station.rules" /etc/udev/rules.d/70-de-station.rules
  run_root udevadm control --reload-rules
  run_root udevadm trigger --subsystem-match=usb --action=change
fi
if [[ ! -e /etc/hp/hplip.conf ]] || grep -qx '\[de-station\]' /etc/hp/hplip.conf || grep -q '/current/share/de-station/hplip$' /etc/hp/hplip.conf; then
  printf '%s\n' 'Подключаю справочник моделей HP.'
  hp_config="$build_dir/hplip.conf"
  printf '[hplip]\nversion=3.25.2\n[dirs]\nhome=%s/current/share/de-station/hplip\nrun=/var/run\n[de-station]\nmanaged=true\n' "$install_prefix" > "$hp_config"
  run_root mkdir -p /etc/hp
  run_root install -m 644 "$hp_config" /etc/hp/hplip.conf
fi
printf '\nУстановлено: %s\n' "$bin_dir/de-station"
if [[ ":$PATH:" != *":$bin_dir:"* ]]; then printf 'Добавьте каталог в PATH: %s\n' "$bin_dir"; fi
"$bin_dir/de-station" --help
