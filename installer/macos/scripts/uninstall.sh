#!/bin/bash
# Removes open-ftu completely: driver, FTU Mixer, command-line tools, installer receipts, the
# driver's saved settings and the app's preferences. Asks whether to keep your mixer presets.
#
#   uninstall.sh                     interactive
#   uninstall.sh --keep-presets      keep ~/Library/Application Support/open-ftu/Presets
#   uninstall.sh --remove-presets    remove them too
#   uninstall.sh --dry-run           only list what would be removed (no password needed)
#
# Needs an administrator password (the driver and tools live in system folders).
set -u

DRIVER="/Library/Audio/Plug-Ins/HAL/FTUltraDriver.driver"
APP="/Applications/FTU Mixer.app"
TOOLS=(/usr/local/bin/ftu-ctl /usr/local/bin/ftu-probe /usr/local/bin/ftu-loopback)
SHARE="/usr/local/share/open-ftu"
BUNDLE_PREFIX="org.openftu"
DEVICE_UID="FTUltra8R_UID"
AUDIO_SETTINGS="/Library/Preferences/Audio/com.apple.audio.SystemSettings.plist"
AUDIO_DEVICES="/Library/Preferences/Audio/com.apple.audio.DeviceSettings.plist"
PB=/usr/libexec/PlistBuddy

presets=ask     # ask | keep | remove
dry=0
for a in "$@"; do
  case "$a" in
    --keep-presets) presets=keep ;;
    --remove-presets) presets=remove ;;
    --dry-run|-n) dry=1 ;;
    -h|--help) sed -n '2,10p' "$0"; exit 0 ;;
    *) echo "unknown option: $a" >&2; exit 2 ;;
  esac
done

# The user whose presets and preferences are removed: the one who ran this, also under sudo.
user="${SUDO_USER:-$(id -un)}"
[ "$user" = root ] && user="$(stat -f %Su /dev/console)"
home="$(dscl . -read "/Users/$user" NFSHomeDirectory 2>/dev/null | awk '{print $2}')"
[ -n "$home" ] || home="/Users/$user"
PRESETS="$home/Library/Application Support/open-ftu/Presets"
USER_FILES=(
  "$home/Library/Preferences/$BUNDLE_PREFIX.mixer.plist"
  "$home/Library/Saved Application State/$BUNDLE_PREFIX.mixer.savedState"
  "$home/Library/Caches/$BUNDLE_PREFIX.mixer"
  "$home/Library/HTTPStorages/$BUNDLE_PREFIX.mixer"
)

# Ask about presets first, as the normal user, before asking for the password.
if [ "$presets" = ask ]; then
  n=$(find "$PRESETS" -name '*.ftupreset' 2>/dev/null | wc -l | tr -d ' ')
  if [ "$n" -gt 0 ]; then
    echo "You have $n saved mixer preset(s) in:"
    echo "  $PRESETS"
    while :; do
      printf "Keep them? [K]eep / [r]emove: "
      read -r ans || ans=k
      case "$ans" in ""|k|K|keep) presets=keep; break ;; r|R|remove) presets=remove; break ;; esac
    done
  else
    presets=remove
  fi
fi

if [ "$dry" = 0 ] && [ "$(id -u)" != 0 ]; then
  echo "Removing open-ftu. Administrator password needed."
  exec sudo /bin/bash "$0" "$@" "--$presets-presets"   # the answer travels as an option
fi

act() {   # act <description> <command...>: runs it, or only prints it in a dry run
  local what="$1"; shift
  if [ "$dry" = 1 ]; then echo "  would remove: $what"; else "$@" && echo "  removed: $what"; fi
}
remove_path() { [ -e "$1" ] || [ -L "$1" ] && act "$1" rm -rf "$1"; return 0; }
remove_key() {   # remove_key <plist> <key>
  [ -f "$1" ] && "$PB" -c "Print :$2" "$1" >/dev/null 2>&1 && act "$1 → $2" "$PB" -c "Delete :$2" "$1"
  return 0
}

[ "$dry" = 1 ] && echo "Dry run: nothing is changed."
echo "open-ftu uninstall"

# Quit the mixer app so it doesn't recreate its preferences on exit.
if pgrep -x FTUMixer >/dev/null; then
  if [ "$dry" = 1 ]; then echo "  would quit: FTU Mixer"; else pkill -x FTUMixer; sleep 1; echo "  quit: FTU Mixer"; fi
fi

# Installed files.
remove_path "$DRIVER"
remove_path "$APP"
for t in "${TOOLS[@]}"; do remove_path "$t"; done
remove_path "$SHARE"

# Anything else a package receipt lists that isn't covered above (future versions): report it.
for p in $(pkgutil --pkgs 2>/dev/null | grep -E "^$BUNDLE_PREFIX\.pkg\."); do
  while IFS= read -r f; do
    case "/$f" in
      "$DRIVER"*|"$APP"*|"$SHARE"*|/usr/local/bin/ftu-*) ;;
      /Library|/Library/Audio|/Library/Audio/Plug-Ins|/Library/Audio/Plug-Ins/HAL|/Applications|/usr|/usr/local|/usr/local/bin|/usr/local/share) ;;
      *) [ -e "/$f" ] && echo "  note: receipt $p also lists /$f (left in place, check by hand)" ;;
    esac
  done < <(pkgutil --files "$p" 2>/dev/null)
  act "installer receipt $p" pkgutil --forget "$p" >/dev/null
done

# Settings the driver saved through the audio service (mixer state, USB buffer, sample rate),
# and the audio service's own entries for this device. Restart the audio service first so it no
# longer has the driver loaded, then edit its files, then restart it again to reread them.
if [ "$dry" = 0 ]; then killall coreaudiod 2>/dev/null; sleep 2; fi
remove_key "$AUDIO_SETTINGS" "Plug-In.$BUNDLE_PREFIX.driver"
remove_key "$AUDIO_SETTINGS" "device.$DEVICE_UID"
remove_key "$AUDIO_DEVICES" "$DEVICE_UID"

# Per-user app data.
for f in "${USER_FILES[@]}"; do remove_path "$f"; done
if [ "$presets" = remove ]; then
  remove_path "$PRESETS"
  rmdir "$home/Library/Application Support/open-ftu" 2>/dev/null || true
else
  echo "  kept: $PRESETS"
fi
[ "$dry" = 0 ] && sudo -u "$user" killall cfprefsd 2>/dev/null   # drop the cached app preferences

# Restart the audio service so the driver is unloaded (audio drops out for a second).
if [ "$dry" = 1 ]; then echo "  would restart: coreaudiod"; else killall coreaudiod 2>/dev/null || true; fi

if [ "$dry" = 1 ]; then echo "Dry run finished: nothing was removed."; else echo "open-ftu removed."; fi
exit 0
