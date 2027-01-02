# Privacy policy

**Everything you send to AirPlay Server stays on your PC. Nobody else gets it, including the developer.**

- **No recording.** Your screen, video and audio are shown and played, then gone. They are never saved.
- **No account.** You never sign up or log in.
- **No tracking.** There are no ads, analytics or usage reports.
- **No cloud.** Your device connects to your PC over your own network. The developer has no server that could receive your data.
- **Nothing sold or shared.** The developer never gets your data, so there is nothing to sell or share.

**Does the app use the internet?** Only to check GitHub for a new version and download it. You can turn this off: open **Settings**, then turn off **update checks**. Your screen, video, audio and device details are never part of it.

There is one optional extra, video streaming, which is off unless you turn it on. It is explained [below](#when-the-app-uses-the-internet).

The rest of this page has the details. It covers AirPlay Server for Windows (AirPlayServer) version 1.3.4 and later, published by [xenos1337](https://github.com/xenos1337). Last updated January 2, 2027.

## What the app uses while you are connected

Your iPhone, iPad or Mac sends these to your PC:

- The screen, video and audio you choose to send
- Track title, artist, album and cover art
- Device details: name, identifier, model, system version and IP address
- Playback state and volume

The app needs them to connect and to show and play your content. They are held in memory only, unless you turn on [debug logs](#debug-logs).

## What is saved on your PC

These files stay on your PC. The app never uploads them.

| What | Where | Kept until |
|------|-------|------------|
| Your settings, such as the receiver name, volume and update choices | `%APPDATA%\AirPlayServer\airplay_settings.ini` | You delete it |
| A random key so your devices recognize this receiver | `%APPDATA%\MirrorSim\receiver-pairing-seed.bin` | You delete it |
| Start at sign-in, only if you turn it on | `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, value `AirPlayServer` | You turn it off or uninstall the app |
| Update files, only while an update is being installed (version 1.4.0 and later) | `%TEMP%\AirPlayServer-<id>` | The update finishes or is canceled |
| Debug logs, only if you turn them on | `%LOCALAPPDATA%\AirPlayServer\logs` | You delete them |

Very old versions may have left an `airplay_settings.ini` next to `AirPlayServer.exe`.

### Debug logs

Debug logs help find problems. They are off unless you start the app with `--debug`, and the app then tells you where the log file is.

A log can contain device names, identifiers and IP addresses, AirPlay protocol messages, track title, artist and album, playback and volume events, timing data, and error and crash details. If a device sends a video address the app cannot play, the log includes the start of that address. A log never contains your screen, video, audio, cover art or PIN.

Logs stay on your PC until you delete them. If you choose to post one, for example in a GitHub issue, check it for personal details first. If `%LOCALAPPDATA%` is unavailable, logs are in `AirPlayServer\logs` in the system temporary folder.

## When the app uses the internet

| When | Who it contacts | What they see | How to turn it off |
|------|-----------------|---------------|--------------------|
| Checking for a new version, about once a day. Version 1.4.0 and later can also download it. | GitHub | Your IP address and the app's version | Turn off update checks in Settings |
| Video streaming, an experimental feature in version 1.5.0 and later. An app on your device sends a video address and your PC plays the video from there. | The site hosting the video | Your IP address and which video is loaded, as with a web browser | Already off. It runs only if you turn it on in Settings |
| Running the installer when the .NET 10 Desktop Runtime is missing | Microsoft | Your IP address and the download request | Install .NET 10 yourself first |

These companies handle the requests under their own privacy policies, such as the [GitHub privacy statement](https://docs.github.com/site-policy/privacy-policies/github-privacy-statement) and the [Microsoft privacy statement](https://privacy.microsoft.com/privacystatement).

## On your own network

So that your devices can find your PC, the app announces a name and an identifier on your local network through Apple Bonjour. The name is your PC's name unless you change it in Settings. The identifier is normally your PC's network adapter address.

Not all AirPlay traffic is encrypted on the local network, so use the app on networks you trust, such as your home Wi-Fi.

## How you stay in control

- **You start it.** Nothing is sent until you pick your PC on your device. You can stop at any time.
- **Require PIN** (off by default): you approve each new connection on the PC and enter a four-digit PIN on your device. The PIN is never saved. Without it, any device that can reach your PC on the network can connect.
- **Hide PIN from screen capture** (on by default): keeps the PIN out of supported screen recordings.
- **Hide from captures:** keeps the app's window out of supported screen recordings during a session.
- **Windows Firewall:** the installer allows the app on private and domain networks, not public ones.

## Delete everything

Uninstalling removes the app, its firewall rule and the sign-in entry. To remove the saved files too, quit the app and delete these folders:

- `%APPDATA%\AirPlayServer`
- `%APPDATA%\MirrorSim` (also used by MirrorSim, if you have it installed)
- `%LOCALAPPDATA%\AirPlayServer`

The developer has no data about you, so there is nothing else to delete.

## Questions and changes

Ask in a [GitHub issue](https://github.com/xenos1337/AirPlayServer/issues). Issues are public, so leave out personal details. Changes to this policy appear on this page, with every earlier version in its [history](https://github.com/xenos1337/AirPlayServer/commits/master/PRIVACY.md).
