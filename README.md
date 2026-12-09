# bambu-lan-plugin

A LAN-only stand-in for Bambu Studio's network plugin, for machines Bambu Lab
ships no plugin for: **Linux on ARM** (aarch64).

Bambu Studio itself is open source and runs on ARM Linux (the Flathub build has
an aarch64 version), but talking to a printer goes through Bambu's closed
`libbambu_networking.so`, which Bambu publishes for x86-64 only.  On ARM, Studio
asks you to install the plugin, downloads the x86 one, cannot load it, and asks
again, forever.  This project replaces it with open code that speaks the printer's
LAN protocols (as the community has documented them).

Not affiliated with or endorsed by Bambu Lab.

## What works

With the printer in **LAN mode** (LAN-only mode; newer firmware also wants
**Developer Mode** on for prints sent by anything but Bambu's own plugin):

- **Discovery**: the printer shows up in the Device tab.
- **Connecting** with the printer's access code ("Incorrect password" when it is wrong).
- **The Device tab**: status, temperatures, fans, AMS, lights, every command Studio sends.
- **Print** and **Send to printer storage**: the sliced 3MF goes to the printer by FTPS,
  then the print is started over MQTT, with Studio's options (plate, bed levelling,
  timelapse, AMS mapping, dual-nozzle mapping...).
- **The camera** on printers that stream RTSP (X1, H2D, H2S...), played in Studio.

Not provided: the cloud (Bambu account login, cloud printing, MakerWorld), the
printer's file browser in Studio, and the JPEG camera of the P1 and A1 series.

Tested with Bambu Studio 2.9.2.65 (Flathub, aarch64) on Ubuntu 24.04 with an H2D Pro.
Other models should work (the print command uses `file:///sdcard/` for the X1, P1
and A1 series and `ftp:///` for later ones), but have not been tried: reports welcome.

## Install

```sh
sudo apt install g++ libssl-dev libcurl4-openssl-dev   # Debian / Ubuntu
./build.sh
./install.sh        # into the Flatpak Bambu Studio; close Studio first
```

Then start Bambu Studio, open the Device tab, pick your printer and enter its
access code (on the printer's screen, in the LAN-only mode settings).

`install.sh` keeps Bambu's original plugin files once, in
`~/.var/app/com.bambulab.BambuStudio/config/BambuStudio/plugins-bambu-original/`.
For a non-Flatpak Studio pass its data folder: `./install.sh ~/.config/BambuStudio`.

**If Studio offers to update or reinstall the network plugin, decline**: it would
download Bambu's x86 plugin again.  If it happens, run `./install.sh` again.

The plugin reports Studio's own version to it (read from the Flatpak's metainfo),
so updating Studio does not by itself make it ask for Bambu's plugin; a Studio
release that changes the plugin interface (`src/bambu_networking.hpp`) needs this
updated to match.

Log: `~/.var/app/com.bambulab.BambuStudio/config/BambuStudio/bambu_lan_plugin.log`.

## Extras

`./setup-extras.sh dark` puts Studio in dark mode.  Studio sets its dark mode from
the GTK theme each time it starts and the Flatpak cannot see most desktop themes,
so this gives it Adwaita dark (`./setup-extras.sh light` undoes it).

`./setup-extras.sh spacemouse` lets Studio use a 3Dconnexion SpaceMouse: Studio
reads it from `/dev/hidraw*`, which only root can open by default, so this adds a
udev rule (it asks for your password).

## Without Studio: `tools/bambu-print`

A Python script (standard library only) that sends an exported `.gcode.3mf` to the
printer and starts it, shows its status, pauses, resumes or stops it:

```sh
cp tools/bambu-print ~/.local/bin/
bambu-print --check-login                 # makes ~/.config/bambu-print/printer.ini to fill in
bambu-print --status
bambu-print part.gcode.3mf --plate 1 --ams
```

## Tests

`build.sh` also builds two programs that exercise the libraries against a real
printer (they read its ip and access code from `~/.config/bambu-print/printer.ini`,
and print nothing):

```sh
build/test-plugin build/libbambu_networking.so    # discovery, login, status, Studio's verify_job upload
build/test-camera build/libBambuSource.so out.h264 10
```

## How it works

- `src/bambu_lan_plugin.cpp` is `libbambu_networking.so`: the functions Studio looks
  up in the plugin (`bambu_network_*`, from Studio's `bambu_networking.hpp`), with
  SSDP discovery (M-SEARCH to port 1990, NOTIFY on 2021), MQTT 3.1.1 over TLS to
  port 8883 (`device/<serial>/report` and `/request`, user `bblp`, the access code
  as password), and uploads by implicit FTPS on port 990 (libcurl).  The cloud
  functions answer "not logged in".
- `src/bambu_source.cpp` is `libBambuSource.so`, which Studio's camera view
  (a GStreamer source) reads frames from: an RTSP client over TLS (port 322, digest
  login) that takes the H.264 stream as RTP over the same connection and hands
  Studio one frame at a time.
- On Linux Studio does not check the plugin's signature, only its version.

## Licence

AGPL-3.0-only (see LICENSE).  `src/bambu_networking.hpp` and `src/BambuTunnel.h`
are Bambu Studio's own headers (AGPL-3.0, https://github.com/bambulab/BambuStudio),
which is why this is AGPL too.
