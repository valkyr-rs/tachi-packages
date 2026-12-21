#!/bin/sh
# Tests tachi-update-look.sh in made-up home folders; nothing else is touched.
#   sh test-update-look.sh [ICON-PACK-FOLDER]   (the unpacked upstream icon
#   pack; without it the identical-copy test is skipped)
set -u
here=$(cd "$(dirname "$0")" && pwd)
pack=${1:-}
work=$(mktemp -d) || exit 2
trap 'rm -rf "$work"' EXIT
fails=0
fail() { echo "FAIL $1"; fails=$((fails + 1)); }
mkdir -p "$work/skel/.config" "$work/usr-icons"
cp "$here"/skel/plasma* "$work/skel/.config/"
sed -e "s|/etc/skel|$work/skel|g" -e "s|/usr/share/icons/Slot-Ars-Dark-Icons|$work/usr-icons|g" \
  "$here/tachi-update-look.sh" > "$work/look.sh"
new_home() { h=$work/$1; c=$h/.config; s=$h/.local/state/tachi; mkdir -p "$c" "$s"; }
login() { env -i PATH="$PATH" HOME="$h" sh -eu -c ". '$work/look.sh'" || fail "$1: the script stopped"; }
same() { cmp -s "$1" "$2" || { fail "$3"; diff "$1" "$2"; }; }

# A new account gets the layout and nothing more.
new_home new
login new
same "$c/plasmashellrc" "$work/skel/.config/plasmashellrc" "new: layout"
[ "$(cat "$s/look-version")" = 9 ] || fail "new: version"
ls "$s" | grep -q backup && fail "new: needless backup"

# An older account: only Tachi's old colours and icon name go.
new_home old
echo 8 > "$s/look-version"
cat > "$c/kdeglobals" <<'K'
[ColorEffects:Disabled]
Color=1,2,3

[Colors:Header][Inactive]
BackgroundNormal=1,2,3

[Colors:Window]
BackgroundNormal=1,2,3

[General]
ColorScheme=Tachi
ColorSchemeHash=abc
AccentColor=196,167,231
XftDPI=144
font=Fira Sans,14

[Icons]
Theme=Tachi

[KDE]
SingleClick=true

[KScreen]
ScaleFactor=1.5

[WM]
activeBackground=1,2,3
activeFont=Fira Sans,14
K
cat > "$work/want" <<'K'

[General]
XftDPI=144
font=Fira Sans,14

[Icons]

[KDE]
SingleClick=true

[KScreen]
ScaleFactor=1.5

[WM]
activeFont=Fira Sans,14
K
cp "$c/kdeglobals" "$work/before"
printf '[Theme]\nname=mytheme\n' > "$c/plasmarc"
printf '[org.kde.kdecoration2]\nlibrary=org.kde.mine\ntheme=Mine\n' > "$c/kwinrc"
printf '[Containments][1]\nwallpaper=mine\n' > "$c/plasma-org.kde.plasma.desktop-appletsrc"
printf '[KSplash]\nEngine=KSplashQML\nTheme=com.example.mine\n' > "$c/ksplashrc"
for f in plasmarc kwinrc plasma-org.kde.plasma.desktop-appletsrc ksplashrc; do cp "$c/$f" "$work/$f"; done
login old
grep -v '^$' "$c/kdeglobals" > "$work/got"
grep -v '^$' "$work/want" > "$work/want2"
same "$work/got" "$work/want2" "old: kdeglobals"
for f in plasmarc kwinrc plasma-org.kde.plasma.desktop-appletsrc ksplashrc; do same "$c/$f" "$work/$f" "old: $f changed"; done
[ ! -e "$c/plasmashellrc" ] || fail "old: half a layout added"
same "$work/before" "$(ls "$s"/look-backup-*/kdeglobals)" "old: backup"

# Another scheme, or Tachi's with another accent: nothing changes.
for scheme in 'ColorScheme=BreezeDark' 'AccentColor=1,2,3'; do
  new_home "own-$scheme"
  printf '[Colors:Window]\nBackgroundNormal=9,9,9\n\n[General]\n%s\n\n[WM]\nactiveBackground=9,9,9\n' "$scheme" > "$c/kdeglobals"
  cp "$c/kdeglobals" "$work/before"
  login "$scheme"
  same "$c/kdeglobals" "$work/before" "$scheme: colours changed"
  ls "$s" | grep -q backup && fail "$scheme: needless backup"
done

# Splash: KDE's own goes back to none, in both places; none stays none.
for theme in '' 'Theme=None' 'Theme=org.kde.breeze.desktop'; do
  new_home "splash-$theme"
  mkdir -p "$c/kdedefaults"
  printf '[KSplash]\nEngine=KSplashQML\n%s\n' "$theme" | tee "$c/ksplashrc" > "$c/kdedefaults/ksplashrc"
  login "splash $theme"
  grep -q '^Engine=none' "$c/ksplashrc" && grep -q '^Engine=none' "$c/kdedefaults/ksplashrc" ||
    fail "splash '$theme' not reset"
done

# Icons: a personal set stays, login after login; an exact copy goes.
new_home icons
i=$h/.local/share/icons/Slot-Ars-Dark-Icons
mkdir -p "$i"
echo mine > "$i/index.theme"
login "own icons" && login "own icons again"
[ -f "$i/index.theme" ] || fail "own icon set deleted"
if [ -n "$pack" ]; then
  new_home pack
  i=$h/.local/share/icons/Slot-Ars-Dark-Icons
  mkdir -p "${i%/*}"
  cp -R "$pack" "$i"
  echo changed > "$i/places/mine.svg"
  login "changed pack"
  [ -d "$i" ] || fail "changed icon pack deleted"
  rm "$i/places/mine.svg" "$s/own-icons"
  login "exact pack"
  [ ! -e "$i" ] || fail "exact icon pack copy kept"
else
  echo "identical icon pack: skipped (no pack given)"
fi
[ "$fails" = 0 ] && echo "tachi-update-look: all tests passed"
exit "$fails"
