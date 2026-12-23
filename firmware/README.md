# firmware/

E-MU's own firmware for its USB audio boxes, as E-MU shipped it. This is
what the panel's **Update firmware…** sends.

| File | What it is |
|---|---|
| `EMU_USB_AUDIO_2007-11-19_v8.04.pkg` | the firmware image, version 8.04 built 19.11.2007, 228 336 bytes |
| `CHANGELOG.TXT` | E-MU's release notes for 8.04 |
| `SHA-256.TXT` | the image's SHA-256 |

**Where it comes from:** the `Audio\UFU\` folder of E-MU's last Windows
driver download (1.30.07). That folder is E-MU's firmware updater, which
flashes this image onto the 0202, the 0404 and the Tracker Pre. The files
here are byte for byte what that download holds. The image is encrypted,
and the box decodes it itself. Nothing in this project changes it, and
nothing could.

**Only this exact file is sent.** `engine/emusbk_fwupdate.c` holds its size
and SHA-256 (`F11204FF…F6AE`). The panel and the service both refuse any
other file, whatever its name. The 0204 is not one of the image's targets,
and it is refused too.

**Not under this project's licence.** These files are E-MU's:
"Copyright (c) 2007 E-MU Systems. All rights reserved." (`CHANGELOG.TXT`).
The GPL that covers the rest of this repository does not apply to them.
They are kept here unmodified, with E-MU's notice, so that the boxes can
still be updated on Linux and macOS, where E-MU's updater never ran. If you hold the rights and want
them removed, open an issue.
