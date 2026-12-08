# Log-in on the LCD console (tty1): run yaft so Japanese text can be shown.
# Leaving yaft (exit) logs out. If yaft cannot start, the plain English
# console is used instead. `touch /etc/exword/no-yaft` turns this off.
# Skipped when a desktop is installed, since startx also runs on tty1.
if [ "$(tty 2>/dev/null)" = /dev/tty1 ] && [ "${TERM:-}" = linux ] \
   && [ ! -e /etc/exword/no-yaft ] && [ -c /dev/fb0 ] \
   && command -v yaft >/dev/null 2>&1 && ! command -v startx >/dev/null 2>&1; then
    LANG=ja_JP.UTF-8 yaft && exit
    echo "yaft could not start; using the plain console (English)."
fi
