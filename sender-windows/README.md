# webOS Second Screen for Windows

Turns an HP TouchPad (webOS 3.0.5) into a wireless **second monitor for a
Windows PC**: a real extra display that you arrange like any other, streamed
to the TouchPad over WiFi, with taps on the TouchPad driving the mouse. It is
the Windows counterpart of the Mac sender in [`../sender`](../sender), and
speaks the same protocol ([`../receiver/PROTOCOL.md`](../receiver/PROTOCOL.md)),
so the same TouchPad app works with either.

## Install

1. **TouchPad:** install *webOS Second Screen* from the
   [webOS Archive App Catalog](https://appcatalog.webosarchive.org/app/webOSSecondScreen).
   The TouchPad must be on the same WiFi network as the PC.
2. **PC:** download `webOS-SecondScreen-Setup-<version>.exe` from the
   [Releases](https://github.com/webOSArchive/webos-secondscreen/releases)
   page and run it. Windows 10 (1703 or later) or 11, 64-bit.
   - **"Windows protected your PC" (SmartScreen):** the installer isn't
     code-signed, so Windows warns about it. Click **More info**, then
     **Run anyway**.
   - Approve the **administrator prompt**. That is the only one: the
     installer uses it to add the virtual display driver, open the
     firewall for the TouchPad, and install the app.
   - Windows may ask **"Would you like to install this device software?"**
     for *SignPath Foundation*. That is the virtual display driver's
     publisher; click **Install**. If Windows asks to restart, do.
3. Start **webOS Second Screen** from the Start menu (the installer offers to
   start it for you, and to start it whenever Windows does). It sits in the
   notification area; Windows 11 may tuck new icons under the **^** arrow,
   and you can drag it onto the taskbar to keep it in view.
4. Open the app on the TouchPad. It finds the PC by itself within a few
   seconds (see the main [README](../README.md) for how discovery works and
   how to set the address by hand).

The new display appears to the **right** of your main one, at 1024×768.
Move it under **Settings → System → Display** like any monitor, and drag
windows onto it to put them on the TouchPad.

## Using it

- **Tap** to click, **double-tap** to double-click, **drag** to drag.
- The notification-area icon shows what the sender is doing (*Waiting for
  TouchPad…*, *Second screen on 192.168.x.y*, *Mirroring to 192.168.x.y*).
  Right-click it for the log, or to quit.
- **Elevated windows don't respond to touches.** Windows doesn't let an
  ordinary app send mouse input to programs running as administrator (that
  protection is called UIPI), and the same applies to the sign-in screen and
  UAC prompts, which also can't be shown on the TouchPad. Use the PC's own
  mouse for those.
- **If the TouchPad shows a copy of your main screen** instead of a second
  one, Windows isn't extending onto the virtual display (Win+P set to
  *Duplicate* or *PC screen only*, say). A notification says *TouchPad is
  mirroring this screen*: press **Win+P**
  and choose **Extend**, and the TouchPad switches over by itself within a
  few seconds.
- With no virtual display at all (if the driver couldn't be installed), the
  app mirrors your main display instead, letterboxed to fit.

## Uninstall

**Settings → Apps → Installed apps → webOS Second Screen → Uninstall.**
It removes the app, its firewall rule and sign-in entry, and the virtual
display driver, but only if this installer put the driver there: a Virtual
Display Driver you installed yourself is left alone. Two small things stay
behind: the driver's settings folder `C:\VirtualDisplayDriver`, and the
installer's log `%ProgramData%\webOSSecondScreen\install.log`, kept in case
the driver removal needs looking into. Delete either by hand if you like.

## Building

Needs Visual Studio 2022 (or its Build Tools) with the C++ workload; the
CMake and Ninja that ship with it are used. Nothing else.

```powershell
.\build.ps1                       # → build\secondscreen-sender.exe
.\build.ps1 -Installer            # also builds the installer (needs Inno Setup 6)
.\build.ps1 -BuildDir C:\tmp\ssb  # build somewhere else
```

`secondscreen-sender --help` lists the command-line options; `--mirror`,
`--display N`, `--dry-run` and `--list-displays` are the useful ones for
testing. The app logs to `%LOCALAPPDATA%\webOSSecondScreen\sender.log`; the
installer's own steps (driver, display settings) log to
`%ProgramData%\webOSSecondScreen\install.log`. The version number lives in
[`VERSION`](VERSION) and must match the Mac sender's, as both share one
release stream; the app checks GitHub for a newer release at startup and
says so in its notification-area icon.

## How it works

Desktop Duplication captures the display; the frame is letterboxed onto a
1024×768 canvas and JPEG-encoded with WIC, then sent over a single TCP
connection with latest-frame-wins pacing, in 16 KB pieces so the pointer's
10-byte position updates (60 Hz) can slip in between them. Touches come back
on the same connection and are injected with `SendInput`. The second screen
is a monitor of the [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)
(MIT), found by its monitor name and kept at 1024×768 by the app itself.
The source comments say why each piece is the way it is; most of them record
something learned on real hardware with the Mac sender.

## Licences

webOS Second Screen: see [`../LICENSE`](../LICENSE). The bundled Virtual
Display Driver (`third_party/vdd`, driver 11.30.4.434 from VDD release
25.7.23): MIT, see [`third_party/vdd/LICENSE.txt`](third_party/vdd/LICENSE.txt).
