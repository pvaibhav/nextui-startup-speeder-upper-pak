# Startup Speeder Upper

Makes the TrimUI Brick, Brick Hammer and Brick Pro start in about
2.5 seconds instead of 15. One button to speed up, one button to undo.

| Before | v1.1.1 | v2.0.0 |
|---|---|---|
| 14.8–15.0 s | 5.5–5.8 s | 2.4–2.5 s |

*(Measured on TrimUI Brick Hammer at 2.4 s and Brick Pro at 2.5 s with NextUI from power-on to `keymon.elf`.)*

<img src="docs/screenshots/offer.png" alt="Your Brick took 14.9 seconds to start. Let's dunk that down to about 2.5." width="400">

## Install

**On NextUI:** find it in Pak Store under System. Or copy
`Startup.Speeder.Upper.pakz` from the
[latest release](https://github.com/pvaibhav/nextui-startup-speeder-upper-pak/releases/latest)
to the SD card's root and restart.

**On anything else (TrimUI stock OS, Spruce, CrossMix, MinUI):** plug the
Brick into a computer and open the
[web installer](https://pvaibhav.github.io/nextui-startup-speeder-upper-pak/)
in Chrome or Edge. It asks the same questions, on a web page. No SD card
needed.

Upgrading from v1.x works directly in place and automatically restores v1's
`/rom` and `/overlay` edits back to TrimUI stock.

## Use

1. Open Startup Speeder Upper in **Tools** and press **A**.
2. The Brick restarts. Faster.
3. Press **A** at "Keep the changes?".

<img src="docs/screenshots/keep.png" alt="Started in 2.4 sec. Keep the changes?" width="400">

**B**, or no answer for 15 seconds (120 seconds on the web installer), puts
everything back and restarts.

Open the tool again to see the seconds you're saving, or to go back to the
slow lane.

<img src="docs/screenshots/fast-lane.png" alt="That's 12.5 seconds less waiting. Remove the tweaks?" width="400">

## Needs

- A TrimUI Brick (`TG3040`), Brick Hammer (`TG3040`), or Brick Pro (`TG4040`)
  on TrimUI firmware 1.1.1. Anything else gets a polite no.
- NextUI with startup hooks, or the web installer and a USB cable.

## What stops happening at startup

- Waiting for a computer's flashing tool that isn't there.
- Printing boot messages to a serial port nobody's listening to.
- Running early U-Boot uncached and doing thousands of linear device-tree scans.
- Power-cycling positively identified `jd9168` panels twice and reading the
  kernel sequentially after display delays instead of during them.
- Running kernel SLUB allocator debugging checks on every boot allocation.
- Spawning dozens of serial shell scripts before mounting the SD card and
  handing off to your menu.
- Blocking the first frame on USB host and Wi-Fi controller initialization.
- Requiring a 1-second power-button hold to turn on (shortened to a 128 ms tap on the AXP2202 PMIC).

Undo puts everything back exactly the way TrimUI shipped it. TrimUI's `/rom`
and `/overlay` partitions are never modified. For the curious:
[docs/how-it-works.md](docs/how-it-works.md).

## Credits

The tweaks come from boot research for [BaseOS](https://github.com/pvaibhav/BaseOS).

The dialogs are [minui-presenter](https://github.com/josegonzalez/minui-presenter)
by Jose Diaz-Gonzalez.

## Building

`tools/build.sh` writes `dist/Startup.Speeder.Upper.pakz` and the web
installer in `dist/web`. A tag matching the version in `pak.json` publishes
both. The "Web installer" workflow, run by hand, publishes the page alone.

[MIT License](LICENSE). Third-party files: [THIRD-PARTY.md](THIRD-PARTY.md).
