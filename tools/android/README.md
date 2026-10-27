# NC-Pad Android app

A small Android app (Android 8.0+) that shows the Raspberry Pi web dashboard full screen.
The dashboard pages, controls and safety checks all live on the Pi
(`tools/pi/dashboard/`); the app adds:

- a **Pi address** setting (asked on first launch; change it later from the dashboard sidebar,
  *App settings: Pi address*, or from the offline screen),
- the file picker for **firmware upload** (any file type; the Pi checks the image),
- saving the **event log** to Downloads,
- pull-to-refresh, back navigation, and a **Can't reach the dashboard** screen with Retry.

Links that leave the dashboard open in the phone's browser. The app follows the phone's
light/dark setting.

## Install on a phone

1. Copy the APK (`tools/android/app/build/outputs/apk/release/app-release.apk` after a build) to the phone.
2. Open it and allow installs from that source when Android asks.
3. On first launch enter the Pi address, e.g. `ncpad.local:8080`. If the phone cannot resolve
   `.local` names, use the Pi's IP address instead (`hostname -I` on the Pi), e.g. `192.168.88.32:8080`.

The phone must be on the same Wi-Fi/LAN as the Pi. Where there is no Wi-Fi, the Pi runs its own
**NC-Pad** hotspot: join it and use the address `10.42.0.1:8080`
(see [docs/README-network.md](../../docs/README-network.md)). The dashboard is plain HTTP on the local
network, so the app allows cleartext traffic; do not expose the Pi to the internet.

## Test status (v1.0)

Checked on an Android emulator against a simulated dashboard: first-launch address prompt,
address validation, live dashboard pages, light theme following the phone, and the
*App settings: Pi address* entry reopening the prompt with the saved address.
Not yet checked on a real phone or with the real Pi: the offline screen, the firmware file
picker, saving the event log, and `.local` name resolution.

The sidebar entry and log saving need the dashboard files from the same commit (v2.1) on the Pi.

## Build

Requires the Android SDK (platform 34) and JDK 17+. From this folder:

```sh
./gradlew assembleRelease        # Windows: gradlew.bat assembleRelease
```

`local.properties` (not in git) points at the SDK, e.g. `sdk.dir=C:/Users/<you>/AppData/Local/Android/Sdk`.

## Signing

Release builds are signed with `keystore/ncpad-release.jks`, configured in `keystore.properties`.
Neither is in git. A backup copy is in `Documents/NC_PAd_backups/android-signing/`. Keep it:
an update only installs over an existing app when it is signed with the same key. Without
`keystore.properties` the release build is unsigned.

For each new release, raise `versionCode` (and `versionName`) in `app/build.gradle.kts`.
