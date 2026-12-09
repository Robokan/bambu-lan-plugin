#!/bin/sh
# Optional extras for Bambu Studio on Linux (Flatpak).
#   ./setup-extras.sh dark        Studio in dark mode.  Studio sets its dark mode from
#                                 the GTK theme each time it starts, and the Flatpak
#                                 cannot see most desktop themes: give it Adwaita dark.
#   ./setup-extras.sh light       undo that.
#   ./setup-extras.sh spacemouse  let Studio read a 3Dconnexion SpaceMouse: Studio reads
#                                 it through /dev/hidraw*, which only root can open by
#                                 default.  Adds a udev rule (asks for your password).
set -e
case "$1" in
dark)
    flatpak override --user --env=GTK_THEME=Adwaita:dark com.bambulab.BambuStudio
    echo "Dark: restart Bambu Studio." ;;
light)
    flatpak override --user --unset-env=GTK_THEME com.bambulab.BambuStudio
    echo "Light: restart Bambu Studio." ;;
spacemouse)
    printf '%s\n' \
      '# 3Dconnexion devices, readable by the person logged in (Bambu Studio reads hidraw)' \
      'KERNEL=="hidraw*", ATTRS{idVendor}=="256f", TAG+="uaccess"' \
      'KERNEL=="hidraw*", ATTRS{idVendor}=="046d", ATTRS{idProduct}=="c6[0-9a-f][0-9a-f]", TAG+="uaccess"' \
      | sudo tee /etc/udev/rules.d/70-3dconnexion-hidraw.rules >/dev/null
    sudo udevadm control --reload && sudo udevadm trigger
    echo "SpaceMouse: unplug and replug it if Studio does not see it, then restart Studio." ;;
*)
    sed -n '2,9p' "$0"; exit 2 ;;
esac
