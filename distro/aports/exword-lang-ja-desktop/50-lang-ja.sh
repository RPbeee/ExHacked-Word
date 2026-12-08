# Sourced by ~/.xinitrc before the window manager starts (exword-lang-ja-desktop)
export LANG=ja_JP.UTF-8

# Japanese input: fcitx5 + Anthy, used through XIM by xterm and GTK/Qt apps
export XMODIFIERS=@im=fcitx
export GTK_IM_MODULE=xim
export QT_IM_MODULE=xim
xrdb -merge /usr/share/exword-lang-ja-desktop/Xresources
fcitx5 -d >/dev/null 2>&1
