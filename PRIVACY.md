# Privacy policy

Last updated: January 2, 2027

This policy covers AirPlay Server for Windows (AirPlayServer), published by [xenos1337](https://github.com/xenos1337), version 1.3.4 and later.

AirPlay Server runs entirely on your PC. It has no accounts, ads, analytics or telemetry, and there is no server operated by the developer. The developer does not receive, sell or share any of your data.

## What the app processes

While a device is connected, the app receives the following from it over your local network:

- The screen, video and audio you send
- Track title, artist, album and cover art
- Device details such as its name, identifier, model, operating system version and IP address
- Playback state and volume

The app uses this data only to connect, play and show the content, and to control playback. It is kept in memory. The app does not record the screen, video or audio.

## What is stored on your PC

| Data | Location | Kept until |
|------|----------|------------|
| Settings: receiver name, display, volume, security and update choices, plus the last update check and version notes | `%APPDATA%\AirPlayServer\airplay_settings.ini` | You delete it |
| A random key that identifies this receiver to your devices | `%APPDATA%\MirrorSim\receiver-pairing-seed.bin` | You delete it |
| Sign-in entry, only if you turn on starting at sign-in | `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, value `AirPlayServer` | You turn it off or uninstall the app |
| Update files, only while an update is being installed (version 1.4.0 and later) | `%TEMP%\AirPlayServer-<id>` | The update finishes or is canceled |
| Debug logs, only if you turn them on | `%LOCALAPPDATA%\AirPlayServer\logs` | You delete them |

Versions that kept settings next to `AirPlayServer.exe` may have left an `airplay_settings.ini` there.

### Debug logs

Debug logging is off by default. It runs only when you start the app with `--debug`, and the app then shows a message with the log file's location.

Logs can contain device names, identifiers and IP addresses, AirPlay protocol messages, track title, artist and album, playback and volume events, timing data, and error and crash details. If a device sends a video address the app cannot play, the log includes the start of that address. Logs do not contain the screen, video, audio, cover art or the PIN.

If `%LOCALAPPDATA%` is unavailable, logs are written to `AirPlayServer\logs` in the system temporary folder. Logs are never uploaded or deleted automatically. Check a log for personal details before you share it, for example in a public GitHub issue.

## What leaves your PC

**Local network.** So that your devices can find the receiver, the app announces its name and a device identifier on the local network through Apple Bonjour. The name is the PC's name unless you change it. The identifier is normally the PC's network adapter address. The app also exchanges the messages needed for the AirPlay connection with your device.

**Update checks.** Release versions contact GitHub about once a day to look for a new version. From version 1.4.0, the app also downloads updates from GitHub when you choose to update or turn on automatic updates. GitHub receives your IP address and the app's version. Turn update checks off in Settings.

**Video streaming (version 1.5.0 and later).** This experimental feature is off by default. When you turn it on and an app on your device sends a video address, your PC loads the video directly from that address. The site hosting it receives your IP address and the request, as it would from a web browser.

**Installer.** If the .NET 10 Desktop Runtime is missing, the installer downloads it from Microsoft.

GitHub, Microsoft and video sites handle these requests under their own privacy policies. See the [GitHub privacy statement](https://docs.github.com/site-policy/privacy-policies/github-privacy-statement) and the [Microsoft privacy statement](https://privacy.microsoft.com/privacystatement).

## Your controls

- **Connections:** a device can connect only while the app is running. You start each session from your device and can end it from either side.
- **Require PIN:** off by default. When on, you approve a new connection on the PC and enter a temporary four-digit PIN on the device. The PIN is kept only in memory. Without it, any device that can reach the PC on the network can connect.
- **Hide PIN from screen capture:** on by default. Keeps the PIN window out of supported screen capture.
- **Hide from captures:** keeps the receiver window out of supported screen capture during a session.
- **Windows Firewall:** the installer allows the app on private and domain networks, not public ones.
- **Update checks, automatic updates, video streaming and starting at sign-in** can each be turned on or off in Settings where the version has them.

Not all AirPlay traffic is encrypted on the local network, so use the app on networks you trust.

## Deleting your data

Uninstalling removes the app, its firewall rule and the sign-in entry. Settings, the receiver key and any debug logs stay. To remove them, quit the app and delete these folders:

- `%APPDATA%\AirPlayServer`
- `%APPDATA%\MirrorSim` (also used by MirrorSim, if you have it installed)
- `%LOCALAPPDATA%\AirPlayServer`

The developer holds no data about you, so there is nothing to request or delete elsewhere.

## Changes and contact

Changes to this policy are published on this page, and its [history](https://github.com/xenos1337/AirPlayServer/commits/master/PRIVACY.md) shows every earlier version. For questions, open an issue on [GitHub](https://github.com/xenos1337/AirPlayServer/issues). Issues are public, so leave out personal details.
