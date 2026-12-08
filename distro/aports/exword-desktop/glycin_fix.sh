# Preload the GTK3/glycin 128 MiB workaround (built by exword-desktop or setup_alpine_sd.sh)
for _glycin in /usr/lib/libglycin_fix.so /usr/local/lib/libglycin_fix.so; do
    if [ -f "$_glycin" ]; then
        case ":${LD_PRELOAD:-}:" in
            *:"$_glycin":*) ;;
            *) export LD_PRELOAD="$_glycin${LD_PRELOAD:+:$LD_PRELOAD}" ;;
        esac
        break
    fi
done
unset _glycin
