# Meshcore Zero

A Flipper Zero app that uses a Retia Nibble Zero as a MeshCore radio. The Nibble Zero is a Waveshare ESP32-S3-Zero plus a Seeed Wio-SX1262 LoRa radio. The Flipper powers the board from its GPIO 5V pin and talks to it over the header UART. The phone MeshCore app still pairs with the radio over Bluetooth.

The app shows up as **Meshcore Zero** in the Flipper's GPIO apps. It is built for official Flipper firmware 1.5.1 (API 88.2).

![Flipper Zero with the Nibble Zero mounted above it, both screens showing the node name FlipperMesh](photos/IMG_0347.jpg)

## What it does

- Turns on the Flipper's GPIO 5V, then connects to the Nibble companion.
- Shows the node name from the radio's self-info frame.
- Reads plain text and direct messages into a list of the last 12. Up and Down scroll that list. The read does not remove the messages from the radio, so the phone can still sync them. The Nibble image has to understand that peek command.
- Left opens the eight channel slots already on the radio. OK opens a named channel and shows only that channel's messages. Up and Down scroll them. The next message goes to the open channel. OK on an empty slot asks whether the new channel is Public, a hashtag, or private, then writes it into that slot.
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

The Nibble runs a MeshCore 1.19.0 companion build (tag `companion-v1.19.0`, build environment `nibble_zero_connect_companion_radio_ble_flipper_`). Official MeshCore releases skip this board.

- It keeps Bluetooth for the phone and adds the Flipper UART (`SERIAL_RX=44`, `SERIAL_TX=43`).
- GPIO1, the user button, has an internal pull-up. Without it the pin floats, looks held, and the radio drops into CLI rescue, so the phone cannot connect.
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

## Usage

1. Start **Meshcore Zero** from the GPIO category of the apps menu. The app turns on 5V and connects to the radio.
2. Once connected, the screen title is the open channel, starting with Public. Up and Down move through that channel's messages. The bottom line shows the place in that channel, such as `3/12`.
3. Press Left for the channel list. Up and Down move through slots 0 to 7. A star marks the channel you are reading. OK opens a named slot and shows its messages, newest first. Back returns without changing the channel.
4. OK on an empty slot asks which type to add. Public writes the shared Public channel into that slot. Hashtag asks for a name, puts a # in front of it, and uses the key anyone can work out from that name. Private asks for a name and writes a random key that stays on the radio. A short Back on the name screen returns to the type list. A filled slot is left as it is.
5. Press OK to open the keyboard. Move with the D-pad and press OK to type a letter. The Save key sends the message, up to 40 characters. A short Back leaves without sending. Hold Back, or use the backspace key, to delete. The first letter is a capital. Hold OK on a letter for the other case. Hold OK on the underscore key to type a space.
6. Press Back on the chat screen to exit. 5V stays on so the radio keeps running for the phone.

![Composing "hello world" on the Public channel](photos/IMG_0350.jpg)

## Startup crash fix

Starting the app used to crash the Flipper with `furi_check failed` unless 5V was already on. Enabling 5V made the Nibble's UART line twitch, the Flipper treated that as an expansion module and took the serial port, and the app then failed its check when it tried to acquire the port. The app now turns expansion detection off before it enables 5V, and turns it back on when it exits.

## License

[MIT](LICENSE) © 2026 Zachary Guinn
