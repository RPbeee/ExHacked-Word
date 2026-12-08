# LANG=ja_JP.UTF-8 wherever the terminal can draw Japanese. The kernel console
# on the LCD (TERM=linux) has no Japanese glyphs, so it stays C.UTF-8; yaft,
# X terminals and the USB serial console (drawn by the host PC) get ja_JP.
case "${TERM:-linux}" in
    linux|dumb) ;;
    *) export LANG=ja_JP.UTF-8 ;;
esac
