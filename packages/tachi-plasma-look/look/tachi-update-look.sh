# Plasma runs this before a session starts (plasma-workspace/env).
#
# Tachi's look reaches a new account through /etc/skel and /etc/xdg, but an
# account's own saved settings hide it. When Tachi's look changes (tachi_look
# goes up), this runs once per account, at its next login, and clears only
# what an older Tachi look left there: Tachi's own old colours and icon name.
# Everything a person chose stays: fonts, scaling, clicks, other colours,
# panels, widgets and wallpaper. The settings file is copied first, to
# ~/.local/state/tachi/look-backup-<date>.
tachi_look=9
tachi_cfg=${XDG_CONFIG_HOME:-$HOME/.config}
tachi_state=${XDG_STATE_HOME:-$HOME/.local/state}/tachi
if [ "$(cat "$tachi_state/look-version" 2>/dev/null)" != "$tachi_look" ] && mkdir -p "$tachi_cfg" "$tachi_state"; then
  # The bar and dock: Tachi's layout, only for an account that has none.
  # Plasma keeps the person's own changes in the same files.
  if [ ! -e "$tachi_cfg/plasma-org.kde.plasma.desktop-appletsrc" ] && [ ! -e "$tachi_cfg/plasmashellrc" ]; then
    for tachi_f in plasma-org.kde.plasma.desktop-appletsrc plasmashellrc; do
      [ -f "/etc/skel/.config/$tachi_f" ] && cp "/etc/skel/.config/$tachi_f" "$tachi_cfg/$tachi_f"
    done
  fi
  # Colours: KDE writes a scheme's every colour into the account, so an old
  # copy of Tachi's hides the new one. Another scheme or accent stays whole.
  tachi_f=$tachi_cfg/kdeglobals
  tachi_new=$tachi_state/kdeglobals.new
  if [ -f "$tachi_f" ] && awk '
    FNR == 1 { group = "" }
    /^\[/ { group = $0 }
    NR == FNR {
      if (group == "[General]" && /^ColorScheme=/) scheme = substr($0, 13)
      if (group == "[General]" && /^AccentColor=/) accent = substr($0, 13)
      next
    }
    FNR == 1 {
      ours = (scheme == "" || scheme == "Tachi") && (accent == "" || accent == "196,167,231")
    }
    ours && group ~ /^\[Color(s|Effects):/ { next }
    ours && group == "[General]" && /^(ColorScheme|ColorSchemeHash|AccentColor)=/ { next }
    ours && group == "[WM]" && /^(active|inactive)(Background|Foreground|Blend)=/ { next }
    group == "[Icons]" && $0 == "Theme=Tachi" { next }
    { print }' "$tachi_f" "$tachi_f" > "$tachi_new" && ! cmp -s "$tachi_f" "$tachi_new"; then
    tachi_backup=$tachi_state/look-backup-$(date +%Y%m%d-%H%M%S)
    mkdir -p "$tachi_backup" && cp -p "$tachi_f" "$tachi_backup/" && cat "$tachi_new" > "$tachi_f"
  fi
  rm -f "$tachi_new"
  echo "$tachi_look" > "$tachi_state/look-version"
fi
# KDE writes the look's defaults into the account (kdedefaults), and its
# splash entry there turns on Plasma's own splash, which falls back to
# KDE's logo on black and keeps Tachi's loading screen from starting. Only
# that goes back to none: no theme, or one of KDE's own (org.kde.*), as in
# tachi-splash. Any other splash was picked by the person and stays.
for tachi_f in "$tachi_cfg/kdedefaults/ksplashrc" "$tachi_cfg/ksplashrc"; do
  if [ -f "$tachi_f" ] && awk '
    /^\[/ { group = $0 }
    group == "[KSplash]" && /^Engine=/ { engine = substr($0, 8) }
    group == "[KSplash]" && /^Theme=/ { theme = tolower(substr($0, 7)) }
    END { exit !(engine == "KSplashQML" && (theme == "" || theme == "none" || theme ~ /^org\.kde\./)) }' "$tachi_f"; then
    printf '[KSplash]\nEngine=none\nTheme=None\n' > "$tachi_f"
  fi
done
# A copy of Tachi's icon set saved into the account (KDE's Get New Icons)
# hides the installed one and every update to it. It goes only while it is
# exactly the pack Tachi was made from; one with any change is the person's
# own. A kept folder is looked at again only after it changes.
tachi_f=${XDG_DATA_HOME:-$HOME/.local/share}/icons/Slot-Ars-Dark-Icons
if [ -d "$tachi_f" ] && [ ! -L "$tachi_f" ] && [ -d /usr/share/icons/Slot-Ars-Dark-Icons ] &&
  [ "$(cat "$tachi_state/own-icons" 2>/dev/null)" != "$(ls -ldn "$tachi_f")" ]; then
  tachi_new=$(cd "$tachi_f" && {
    find . -type f ! -name '*icon-theme.cache' -exec sha256sum {} +
    find . -type l
  } | LC_ALL=C sort | sha256sum)
  if [ "${tachi_new%% *}" = e2bcb22d1223a7f0c824219d98cc7a63ab3c7daacf64c677114611bc7780cd3b ]; then
    rm -rf "$tachi_f"
  else
    mkdir -p "$tachi_state" && ls -ldn "$tachi_f" > "$tachi_state/own-icons"
  fi
fi
unset tachi_look tachi_cfg tachi_state tachi_f tachi_new tachi_backup
