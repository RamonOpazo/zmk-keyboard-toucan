# The information channel

ZMK does not tell the computer which layer is active. This module does, for a program that draws the keyboard. It is a
second HID device, which types nothing.

- **It is silent until it is asked**, and it stops 15 seconds after the last time.
- **It only sends where the keys go**: over USB or to one Bluetooth profile, as ZMK has chosen, and never to both.
- Only the central half has it: the keys of the other half arrive there with their positions.

Whoever reads the channel can work out what is typed. Give permission to read it only to who needs it.

## Finding it

USB id `1d50:615e`, and a report descriptor with the usage page `0xFF42` and the usage `0x01`. It starts with the bytes
`06 42 FF 09 01`. The normal keyboard is another device, with the same id.

## The reports

All of them have the id `0x10`, and 16 bytes with it. This is version 1.

**From the computer: "tell me"**

| Byte | What |
|---|---|
| 0 | `0x10`, the id |
| 1 | `1`, the version |
| 2 | `1` to listen, `0` to stop |
| 3 to 15 | `0` |

Send it every 5 seconds. The keyboard answers each one with the state, if the keys go to that computer by that way. If
there is no answer, they go somewhere else, or the keyboard is asleep: forget the state, and go on asking.

**From the keyboard: the state**

| Byte | What |
|---|---|
| 0 | `0x10`, the id |
| 1 | `1`, the version |
| 2 to 5 | the active layers, a bit for each: bit 0 is layer 0. Little endian |
| 6 to 13 | the keys that are down, a bit for each position, in the order of `bindings`. Little endian |
| 14 | the modifiers that are really held, as in HID: from bit 0, left Ctrl, Shift, Alt, GUI, and then the right ones |
| 15 | `0` |

It comes when something changes, and as the answer to each "tell me". It is always the whole state, so a report that is
lost does no harm. If several come together, the last one counts. The highest active layer is the one in use.

Byte 14 has Shift even while a mod-morph hides it from the computer, and does not have the Shift that a key adds by
itself, as in `!`. A one-shot modifier is there from its tap until it is used.
