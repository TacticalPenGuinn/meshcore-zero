# Meshcore Zero

A Flipper Zero app that uses a Retia Nibble Zero as a MeshCore radio. The Nibble Zero is a Waveshare ESP32-S3-Zero plus a Seeed Wio-SX1262 LoRa radio. The Flipper powers the board from its GPIO 5V pin and talks to it over the header UART. The phone MeshCore app still pairs with the radio over Bluetooth.

The app shows up as **Meshcore Zero** in the Flipper's GPIO apps. It is built for official Flipper firmware 1.5.1 (API 88.2).

![Flipper Zero with the Nibble Zero mounted above it, both screens showing the node name FlipperMesh](photos/IMG_0347.jpg)

## What it does

- Turns on the Flipper's GPIO 5V (via the power service), then connects to the Nibble companion. Soft-fails with a clear screen if 5V cannot come up. If the radio never answers, shows **Retry** instead of looping forever.
- Writes startup breadcrumbs to the SD card (`/ext/apps_data/meshcore_zero/boot.log`) so a battery-only crash can be diagnosed without live USB logs.
- Shows the node name from the radio's self-info frame.
- Reads the last 12 messages on the open channel. Up and Down scroll that list. The read does not remove the messages from the radio, so the phone can still sync them. The Nibble image has to understand that peek command.
- Left opens the eight channel slots already on the radio. OK opens a named channel and shows only that channel's messages. Up and Down scroll them. The next message goes to the open channel. OK on an empty slot asks whether the new channel is Public, a hashtag, or private, then writes it into that slot.
- Right opens contacts already stored on the radio (from the phone app). OK opens a direct-message thread with that contact. OK again opens the keyboard; Save sends a DM. Reading still leaves the radio's queue for the phone.
- Buzzes once (~175ms haptic, no sound) when a new channel or DM arrives. History load and rapid bursts are throttled so it does not spam.

![GPIO menu launches Meshcore Zero, Meshcore Zero splash, Connecting, then PenGuinn Hello World](photos/demo-splash-boot.gif)

HQ demos (1080p MP4 + GIF): [splash boot MP4](photos/demo-splash-boot.mp4) · [splash boot GIF](photos/demo-splash-boot.gif) · [DM flow MP4](photos/demo-dm-flow.mp4) · [DM flow GIF](photos/demo-dm-flow.gif)

- While connected, sends the Flipper battery percent (and millivolts) to the radio over UART every ~20s so the Nibble UI can show host charge instead of empty. Needs the Nibble companion build that understands `CMD_SET_HOST_BATTERY` (68).
- Leaves 5V on when you exit, so the radio stays up for the phone.

## Hardware

- Flipper Zero.
- [Retia Nibble Zero kit](https://retia.io/products/nibble-zero-kit): Waveshare ESP32-S3-Zero plus a Seeed Wio-SX1262.
- On a prebuilt kit, leave jumpers J1, J2, and J3 open.

### Wiring

| Nibble Zero | Flipper GPIO | Purpose |
| --- | --- | --- |
| 5V | Pin 1 (5V) | Power, once the app turns GPIO 5V on |
| GND | GND | Common ground |
| GPIO43 (TX) | Pin 14 (RX) | Radio to Flipper serial |
| GPIO44 (RX) | Pin 13 (TX) | Flipper to radio serial |

Serial runs at 115200 baud, 8N1.

Power the Nibble from Flipper pin 1 only after the app has turned GPIO 5V on. Do not power the Nibble from Flipper 5V and the Nibble's USB port at the same time. The Flipper's own USB cable to the computer can stay plugged in.

## Radio firmware

The Nibble runs a MeshCore 1.19.0 companion build (tag `companion-v1.19.0`, build environment `nibble_zero_connect_companion_radio_ble_flipper_`). Official MeshCore releases skip this board. Source of truth: [TacticalPenGuinn/MeshCore](https://github.com/TacticalPenGuinn/MeshCore) branch `nibble-zero-flipper`.

- It keeps Bluetooth for the phone and adds the Flipper UART (`SERIAL_RX=44`, `SERIAL_TX=43`).
- GPIO1, the user button, has an internal pull-up. Without it the pin floats, looks held, and the radio drops into CLI rescue, so the phone cannot connect.
- `CMD_PEEK_RECENT` (67) lets the Flipper read recent texts without draining the phone queue. `CMD_SET_HOST_BATTERY` (68) accepts Flipper percent (+ optional mV) for the radio battery icon (fresh ~90s).
- The mesh region in use is US. The phone app sets that after pairing.
- The public advert name used for this node is `FLIPPERMESH!`.

## Build

With [ufbt](https://github.com/flipperdevices/flipperzero-ufbt):

```sh
ufbt
```

Or from a Flipper firmware tree with `fbt`, with this folder placed under `applications_user/`:

```sh
./fbt fap_meshcore_zero
```

The built app is `dist/meshcore_zero.fap`. `ufbt launch` builds it, installs it on a Flipper connected over USB, and starts it.

GitHub Actions builds the FAP on every push and pull request to `main`, and publishes a GitHub Release:

- **Push / merge to `main`** → updates rolling release tag `meshcore-zero-latest` with `meshcore-zero-latest.fap`
- **Tag `v*`** (for example `v0.7`) → versioned release with `meshcore_zero-v0.7.fap`
- **Actions → Build FAP → Run workflow** → same publish path (optional custom tag)

Workflow artifacts still appear on each run (they expire). Prefer **Releases** for a durable FAP download.

## Usage

1. Start **Meshcore Zero** from the GPIO category of the apps menu. A brief bitmap splash shows **Meshcore** / **Zero** for about two seconds while 5V and the UART come up, then the connecting screen. The app turns on 5V and connects to the radio.
2. Once connected, the screen title is the open channel, starting with Public. Direct messages use an `@name` title. Up and Down move through that channel's messages. Channel chat labels are Left **Ch**, OK **Write**, Right **DM**. A small `3/12` above the buttons is the message place when there is history.
3. Press Left for the channel list. Up and Down move through slots 0 to 7. A star marks the channel you are reading. OK (**Open**) opens a named slot and shows its messages, newest first. Right **Back** (or the physical Back key) returns to the channel chat without changing the open channel.
4. OK on an empty slot (**Add**) asks which type to add. Public writes the shared Public channel into that slot. Hashtag asks for a name, puts a # in front of it, and uses the key anyone can work out from that name. Private asks for a name and writes a random key that stays on the radio. A short Back on the name screen returns to the type list. A filled slot is left as it is.
5. Press Right for contacts. The list comes from the radio, so the contact must already be known to the phone MeshCore app. Left **Back** returns to the channel chat. OK (**Open**) opens that contact's DM thread. On a DM thread, Left **Back** returns to the contact list; OK again opens the keyboard; Save sends the direct message.
6. Press OK on a channel or DM thread to open the keyboard. Move with the D-pad and press OK to type a letter. The Save key sends the message, up to 40 characters. A short Back leaves without sending. Hold Back, or use the backspace key, to delete. The first letter is a capital. Hold OK on a letter for the other case. Hold OK on the underscore key to type a space.
7. Press Back on the channel chat screen to exit. 5V stays on so the radio keeps running for the phone.

### Buttons

The bottom of the screen uses Flipper's standard left / center / right button chrome, so each label sits next to the physical key it belongs to. Channel chat shows **Ch**, **Write**, and **DM**. The channel list shows **Open**/**Add** and Right **Back**. Contacts show Left **Back** and **Open**. A DM thread shows Left **Back** and **Write**. The physical Back key mirrors those Back labels (one level up). A DM title starts with `@`. Lists invert the selected row; a `*` marks the open channel or DM.

| Screen | Key | What it does |
| --- | --- | --- |
| Channel chat | Up, Down | Scroll the open channel. A line that starts with `>` is one you sent. |
| Channel chat | Left | Open the channel list (hint **Ch**). |
| Channel chat | Right | Open the contact list (hint **DM**). |
| Channel chat | OK | Open the keyboard and write on this channel (hint **Write**). |
| Channel chat | Back | Leave the app. 5V stays on. |
| DM thread | Left / Back | Return to the contact list (hint **Back**). |
| DM thread | OK | Open the keyboard and write the DM (hint **Write**). |
| Channel list | Up, Down | Move through the slots. |
| Channel list | OK | Open that channel (**Open**), or ask Public, Hashtag, or Private when the slot is empty (**Add**). |
| Channel list | Right / Back | Close the list and return to channel chat. |
| Contact list | Up, Down | Move through contacts stored on the radio. |
| Contact list | OK | Open a DM thread with that contact (**Open**). |
| Contact list | Left / Back | Close the list and return to channel chat. |
| Type menu | OK | Public writes the shared channel. Hashtag and Private ask for a name. |
| Type menu | Back | Return to the slot list without writing anything. |
| Name prompt | Save | Write the channel into the empty slot you selected. |
| Name prompt | Back | Return to the type menu. |
| Keyboard | OK | Type the highlighted letter. The first letter is a capital. Hold OK on a letter for the other case. Hold OK on `_` for a space. |
| Keyboard | Save | Send the message, up to 40 characters. |
| Keyboard | Back | A short press leaves without sending. Hold Back, or use the backspace key, to delete a letter. |

### Examples

Connecting while the Flipper powers the radio and waits for self-info.

![Meshcore Zero connecting screen with Powering radio](photos/connecting.png)

If the radio never answers, the app stops retrying and shows **Retry** (OK) instead of looping forever.

![Meshcore Zero Radio not found Check 5V / wiring with Retry](photos/radio-not-found-retry.png)

Public channel chat. Left **Ch**, OK **Write**, Right **DM**, with `9/9` above the buttons.

![Public channel showing PenGuinn: Hello! with Ch Write DM buttons](photos/channel-chat.png)

Channel list. The open slot is marked with `*`. OK **Open**, Right **Back**.

![Channels list with Public selected and Open Back buttons](photos/channels-list.png)

Contact list. Left **Back**, OK **Open**.

![Contacts list with PenGuinn selected and Back Open buttons](photos/contacts-list.png)

A DM thread. Left **Back** returns to contacts. OK **Write** opens the keyboard.

![DM thread @PenGuinn showing Go Flight 16! with Back Write buttons](photos/dm-thread.png)

Composing a message. Save sends it.

![Keyboard composing Go SpaceX with save highlighted](photos/keyboard.png)

## Startup crash fix

Starting the app used to crash the Flipper with `furi_check failed` when GPIO 5V was off and USB was unplugged (battery only). Enabling OTG on battery can remount the SD card; that reloads expansion settings and re-arms USART detection while the app holds the port (see [flipperzero-firmware#4531](https://github.com/flipperdevices/flipperzero-firmware/issues/4531)). The expansion worker then hits `furi_check` on a failed acquire.

The app now: disables expansion → enables 5V via the power service → waits for settle → disables expansion again → claims USART (with retries) → keeps re-disabling expansion while running. If 5V never comes up it soft-fails. If the radio never answers it shows **Retry**. 5V stays requested on exit so the radio keeps running for the phone.

### Offline crash breadcrumbs (no live USB)

Stock firmware does not write `furi_check` details to the SD card. This app writes step markers to:

`/ext/apps_data/meshcore_zero/boot.log`

After a crash:

1. Plug USB back in (or remove the SD card).
2. Open that file (qFlipper file manager, or mount the SD elsewhere).
3. The **last line** is the last step that completed before the reboot.

Useful steps: `otg_enable`, `otg_ok_settle`, `uart_acquire`, `uart_ready`, `connect_give_up`, `exit`.

Best live capture without Flipper USB (needs hardware): a Flipper **Developer Board** on the GPIO debug UART, with the Nibble still on USART — that can log through boot/crash/reboot while the Flipper runs on battery.

## License

[MIT](LICENSE) © 2026 Zachary Guinn
