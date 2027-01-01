# Setup guide

This guide goes from a new board to a working panel with your Tuya and/or eWeLink devices.

1. [Toolchain](#1-toolchain)
2. [Build and flash](#2-build-and-flash)
3. [Optional: compile-time defaults (`secrets.h`)](#3-optional-compile-time-defaults-secretsh)
4. [Wi-Fi](#4-wi-fi)
5. [Tuya / Smart Life](#tuya--smart-life)
6. [eWeLink / Sonoff](#ewelink--sonoff)
7. [Phone web app](#7-phone-web-app)
8. [Home screen photos](#8-home-screen-photos)
9. [Restoring the factory firmware](#9-restoring-the-factory-firmware)
10. [Dahua cameras](#10-dahua-cameras)

---

## 1. Toolchain

- [PlatformIO](https://platformio.org/install), either the VS Code extension or the `pio` CLI.
- The project uses the community **pioarduino** platform (Arduino-ESP32 3.x on ESP-IDF 5.x), pinned in
  [platformio.ini](../platformio.ini):
  ```ini
  platform = https://github.com/pioarduino/platform-espressif32/releases/download/55.03.311/platform-espressif32.zip
  ```
  PlatformIO downloads it, together with **LVGL 9.2.2** and **ArduinoJson 7.2.1**, on the first build.
- A USB cable. The board has a CH340 USB-serial chip, so on some systems you may need to install the
  CH340 driver.

## 2. Build and flash

```bash
cd esp32-tuya-ewelink-panel
pio run                  # build only
pio run -t upload        # build + flash
pio device monitor       # serial log (115200 baud, with exception decoder)
```

- Upload speed is set to **230400** baud in `platformio.ini`. With the CH340 on macOS, higher speeds
  (460800/921600) were unreliable. Raise it if your setup allows.
- The first build takes a few minutes, because LVGL and the Montserrat font are compiled.
- Flash layout ([partitions.csv](../partitions.csv)):

  | Partition | Size | Used for |
  |---|---|---|
  | `nvs` | 20 KB | settings, cloud keys, eWeLink tokens, layout |
  | `app0` | 5 MB | firmware (single app slot, no OTA) |
  | `spiffs` (LittleFS) | ~10.9 MB | photos uploaded from the phone, `/scenes.json` |
  | `coredump` | 64 KB | crash dump, summarized in the log on the next boot |

> Changing `partitions.csv` erases the LittleFS contents (uploaded photos and scenes). NVS settings
> keep their offset and survive.

## 3. Optional: compile-time defaults (`secrets.h`)

You can enter everything on the panel or in the web app, so this step is optional. If you flash
many times during development, it can save typing:

```bash
cp include/secrets.example.h include/secrets.h
```

Fill in `WIFI_SSID`, `WIFI_PASSWORD`, `TUYA_ACCESS_ID`, `TUYA_ACCESS_SECRET`, `EWELINK_APP_ID` and
`EWELINK_APP_SECRET` as needed.

- These are only **initial** values. Anything saved on the panel (in NVS) takes precedence.
- `include/secrets.h` is in `.gitignore`. Never commit it.

**Interface language**: a fresh panel starts in English. To make Serbian (Latin script) the default
instead, set `UI_DEFAULT_LANGUAGE` in [include/config.h](../include/config.h) to `"sr"` (the default
is `"en"`). Like the values above, it is only an initial value: a language chosen later on the panel or
in the web app is saved in NVS and takes precedence.

## 4. Wi-Fi

> **Language**: the panel starts in **English**. To switch to Serbian (Latin script), tap the gear
> icon, open the **Web** tab and tap **Srpski** in the **Jezik / Language** row. The panel saves the
> choice and restarts in a few seconds. You can switch back the same way (**English**), or later from
> the phone web app (**Accounts** tab → **Language**).

On the panel: **gear icon → Wi-Fi → Scan**. Pick your network, type the password on the
on-screen keyboard and tap **Save and connect**.

- The ESP32-S3 supports **2.4 GHz only**.
- After it connects, the Wi-Fi tab shows the IP address.
- Recommended: create a **DHCP reservation** (static lease) for the panel in your router. A fixed IP
  makes the web app address and the eWeLink redirect URL stable (see below).

---

## Tuya / Smart Life

The panel uses the **Tuya Cloud OpenAPI** with your own free cloud project. Your Smart Life
(or Tuya Smart) app account is linked to that project, which gives the project access to your devices.

1. Create an account on [iot.tuya.com](https://iot.tuya.com). It can use the same email as your
   Smart Life account.
2. Go to **Cloud → Development → Create Cloud Project**:
   - **Development Method**: Smart Home.
   - **Data Center**: the same region as your Smart Life account. For most of Europe this is
     **Central Europe**. The panel supports:

     | Data center | Endpoint |
     |---|---|
     | Central Europe | `https://openapi.tuyaeu.com` |
     | Western Europe | `https://openapi-weaz.tuyaeu.com` |
     | Western America | `https://openapi.tuyaus.com` |
     | Eastern America | `https://openapi-ueaz.tuyaus.com` |
     | China | `https://openapi.tuyacn.com` |
     | India | `https://openapi.tuyain.com` |
3. In the project, open **Devices → Link App Account → Add App Account** and scan the QR code with the
   Smart Life app (**Me** → scan icon, top right). Your devices now appear in the project.
4. Under **Service API**, make sure **IoT Core** (and *Authorization Token Management*) are
   subscribed.
5. On the project's **Overview**, copy the **Access ID / Client ID** and the
   **Access Secret / Client Secret**.
6. Enter them on the panel (**Settings → Tuya**) or, easier, in the web app (**Accounts** tab). Pick
   the same data center there.

Within a few seconds the **Tuya** dot in the device list turns green and your devices appear.

**New devices**: a device you add to the Smart Life app later shows up on the panel at the next
refresh. No extra step is needed, because the panel always reads the full device list of the linked
account.

**Trial plan**: the free IoT Core *Trial* lasts a few months and has a monthly API call quota.
- When it expires, the panel shows `Tuya 28841002: Tuya trial expired - extend it at iot.tuya.com`.
- Extend it on iot.tuya.com: **Cloud → Cloud Services → IoT Core → Extend Trial Period**. Approval
  usually takes a few hours.
- To save calls, the panel refreshes every 10 s only while someone uses it, and every 5 min
  otherwise.

**Common errors**

| Code | Meaning |
|---|---|
| 1004 | Wrong Access Secret (sign invalid). |
| 1013 | Panel clock is wrong. It waits for NTP; check internet access. |
| 1106 | No permission: the app account is not linked to the project. |
| 2008 | The command is not supported by this device. |
| 28841101 | IoT Core service is not subscribed. |
| 28841105 | Wrong data center, or IoT Core is missing. |

---

## eWeLink / Sonoff

The panel uses the **eWeLink Cloud API v2** with a free **personal developer** app. A personal app
can only sign in with **OAuth2 in a browser**, so linking works like this: the panel shows a QR code,
you sign in to eWeLink on your phone, and eWeLink redirects the browser back to the panel. The panel
then receives its tokens.

### 1. Become a developer

Register on [dev.ewelink.cc](https://dev.ewelink.cc) as a **personal developer**. Approval arrives by
email, usually within 1–3 working days.

### 2. Find the panel's Redirect URL

On the panel open **Settings → eWeLink**, or in the web app the **Accounts** tab. Both show the
**Redirect URL**, for example:

```
http://192.168.1.50/ewelink/callback
```

### 3. Create an app

On dev.ewelink.cc, create an app and enter **exactly** that URL as its **Redirect URL**: plain `http`,
the panel's IP address, and no trailing slash. A new app can take 5–15 minutes to become active.

### 4. Enter the keys

Copy the app's **App ID** and **App Secret** to the panel (**Settings → eWeLink → Save**) or to
the web app (**Accounts** tab → eWeLink → **Save**). Copy-paste in the web app on a computer is the
easiest way.

### 5. Link your account

Tap **Link account** in either place:

- **On the panel**: the panel shows a QR code. Scan it with a phone on the **same Wi-Fi** (not on
  mobile data). The link is valid for 10 minutes.
- **In the web app**: the button opens the eWeLink sign-in page in the same browser.

Sign in with the account you use in the eWeLink app. eWeLink sends the browser back to the panel,
which shows **"Linked!"**. Within seconds the **eWeLink** dot turns green and your
Sonoff devices appear. In the web app they carry a blue **e** icon.

### Tokens and lifetime

- The access token is valid for 30 days. The panel renews it automatically about a week before it
  expires.
- The refresh token is valid for 60 days and is replaced on every renewal. As long as the panel
  runs, it stays signed in indefinitely.
- If the panel is off for **more than 60 days**, the session expires
  ("eWeLink: login expired - link the account again (Settings)"). Tap **Link account** again.
- **Sign out** deletes the stored tokens.

### Does the IP address matter later?

Only while linking. After linking, the panel talks to eWeLink with its stored tokens and never uses the
Redirect URL again. A different IP later does not break anything. You would only need to update the
Redirect URL on dev.ewelink.cc if you ever link the account again from a new IP. A DHCP reservation
avoids that.

### Limits

- The free personal app allows **50,000 API calls per month** and is valid for **one year**. After
  that, renew or recreate it on dev.ewelink.cc.
- Only devices returned by the eWeLink API (Sonoff/CoolKit devices) appear. Third-party devices added
  to the eWeLink app don't.

### If linking fails

| What you see | Cause |
|---|---|
| The sign-in page never returns to the panel | The phone is not on the home Wi-Fi, or the Redirect URL on dev.ewelink.cc doesn't match exactly. |
| "This link has expired" | The QR link is older than 10 minutes. Tap **Link account** again. |
| "Invalid or expired request" | The sign-in took too long, or an old tab was used. Start again. |
| "The panel doesn't have the correct time yet" | The panel hasn't synced NTP yet. Wait a few seconds. |
| "Sign-in failed: …" | The error from eWeLink follows, e.g. wrong App Secret. |

The serial log shows each step (`[web] eWeLink: …`), but never the one-time code or the tokens.

---

## 7. Phone web app

1. On the panel open **Settings → Web**, or long press the home screen photo and tap
   **On phone**.
2. Scan the QR code with a phone on the **same Wi-Fi**. The URL contains the PIN, so the app opens
   directly.
3. If you open `http://<panel-ip>/` by hand, enter the 6-digit PIN shown under **Settings → Web**.

How the PIN works:

- The PIN is **new at every boot**. After a reboot or a new flash, scan the QR code again; an old
  tab asks for the new PIN by itself. The panel's own restart after a language change keeps the PIN,
  so the web app stays logged in.
- After **10 different wrong PINs**, the web app is locked for **60 s**.
- If an alarm PIN is set, **Settings** on the panel (and therefore the QR code) is protected by
  that PIN.

The tabs are described in the [README](../README.md#phone-web-app).

---

## 8. Home screen photos

Each home screen page (up to 6) can have its own photo.

### From the phone (recommended)

In the web app, open **Layout**, select the page and tap **📷 Photo**:

1. Pick a photo.
2. Crop it to 800×480 with your finger or the sliders. The existing markers are drawn on top, so you
   can line them up.
3. Send it to the panel.

Photos are stored in LittleFS (`/bg.rgb565`, `/bg1.rgb565`, …, 768,000 bytes each). **Restore built-in**
switches the first page back to the built-in image.

> Writing a photo to flash can make the screen glitch for a moment. That's expected; see
> [DEVELOPMENT.md](DEVELOPMENT.md#display-pipeline-and-flicker).

### Built-in default image

The first page falls back to an image compiled into the firmware: `assets/background.rgb565`
(800×480, RGB565 little-endian, embedded via `board_build.embed_files`). To replace it:

```bash
python3 tools/make_background.py ~/Pictures/house.jpg   # scale + center-crop to 800x480, dithered RGB565
python3 tools/make_background.py --placeholder          # simple gradient
pio run -t upload
```

`make_background.py` uses only the Python standard library and macOS `sips`.

The repository ships a drawn demo house (`assets/demo-house.svg`, rendered to `assets/demo-house.png`).
The easiest way to use your own house is to upload its photo from the phone (**Layout → 📷 Photo**):
it is stored on the panel, survives firmware updates and never ends up in the repository. If you do
bake your own photo into the firmware, keep the source photo out of git (for example in the ignored
`backup/` folder) before you publish a fork.

---

## 9. Restoring the factory firmware

Before the first flash, you may want to back up the board's original firmware:

```bash
~/.platformio/penv/bin/esptool --port /dev/cu.usbserial-XXXX --baud 230400 \
    read-flash 0x0 0x1000000 backup/factory_full.bin
```

To restore it later:

```bash
~/.platformio/penv/bin/esptool --port /dev/cu.usbserial-XXXX --baud 230400 \
    write-flash 0x0 backup/factory_full.bin
```

`backup/` is git-ignored.

---

## 10. Dahua cameras

The panel reads the camera or recorder directly over your home network (HTTP). The DMSS app uses
Dahua's own cloud connection, which other devices can't use, so the panel needs the local details.

1. Find the **IP address** of the camera or recorder, in DMSS under the device's network settings or in
   your router. Reserve it in the router so it doesn't change.
2. Recommended: in the device's own web page (`http://<its-ip>/`) create a **separate user** with
   live-view rights only.
3. In the web app open **Cameras**, tap **+ Camera** and enter the IP address, channel, user name and
   password. A single camera is channel 1. On a recorder, add one entry per channel with the recorder's
   IP; a new entry copies the previous one and uses the next channel number.
4. Tap **Save cameras**, then **▶ Show**. The camera opens on the panel, and the phone tells you whether
   it works.
5. Optional: drag the camera onto the photo in the **Layout** tab.

Cameras plugged into the **PoE ports of a recorder** are usually on the recorder's private network. Use
the recorder's IP address and the channel number for them.

### Sharper picture from a recorder

Dahua recorders (tested: DH-XVR5108HS-I2) give snapshots only in 352×288, whatever the snapshot settings say.
The panel can show their sub stream instead, in 704×576 and about 2 pictures per second. In the recorder's
web page (**Camera → Encode**; the menu name differs between models) set **Sub Stream 1** of every channel to:

| Setting | Value |
|---|---|
| Compression | **H.264**, profile **Baseline** (sometimes called H.264B) |
| Resolution | 704×576 (D1) |
| Frame rate | 10 |
| I-frame interval | as low as the recorder allows (here 10) |
| Bit rate | 512 kb/s; a higher one makes the panel slower |

- This also changes the low-quality stream in DMSS: sharper, but it uses more data. The main stream, which is
  normally the recorded one, stays the same.
- H.265 and the Main/High profiles don't work on the panel; it then falls back to the small snapshots.

A single IP camera usually gives full-size snapshots, so **HD** is sharp without any changes. For a smoother
picture set its Sub Stream 1 to **MJPEG** or **H.264 Baseline** and use the **SD** button.

Camera passwords are stored on the panel (NVS, not encrypted) and are never sent back to the phone.
