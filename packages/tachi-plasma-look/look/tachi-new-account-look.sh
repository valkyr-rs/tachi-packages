# Plasma runs this before a session starts (plasma-workspace/env).
#
# KDE's first-start setup (plasma-setup) copies its own kdeglobals into the
# account it makes. When its Dark Theme switch is used, that copy carries
# KDE's Breeze look, which then hides Tachi's colours, icons and style. On
# the account's first session, drop that copy, so the account starts with
# Tachi's look from /etc/xdg. The setup leaves remove-autologin.desktop in
# the accounts it makes; others are left alone. Runs once per account.
tachi_config=${XDG_CONFIG_HOME:-$HOME/.config}
tachi_state=${XDG_STATE_HOME:-$HOME/.local/state}/tachi
if [ ! -e "$tachi_state/new-account-look" ]; then
  if [ -e "$tachi_config/autostart/remove-autologin.desktop" ]; then
    rm -f "$tachi_config/kdeglobals"
  fi
  mkdir -p "$tachi_state" && : > "$tachi_state/new-account-look"
fi
unset tachi_config tachi_state
