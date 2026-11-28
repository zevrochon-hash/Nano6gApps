# Nano 6G NanoApps - How to Run (Tethered)

This is a **RAM-only/tethered** install for iPod nano 6G (S5L8723). Reboot/power loss clears resident, hooks, pack, and icons.

## Prerequisites

- iPod nano 6G in disk/connected mode over USB (seen as `Apple, Inc. iPod Nano 6.Gen`).
- Linux host with `sg_raw` (sg3_utils) and Python 3.
- `n6g_scsi.py` helper available (from Build/NanoApps6g/tools or equivalent).
- A built resident and HBPK pack.

## Build resident

```sh
cd system/silver_resident
make clean
make RELOC=0 LINK_VA=0x093c1000 BSS_VA=0x093c3000 PACK_STAGE=0x09500000
```

Output: `system/silver_resident/build/silver_resident.bin`.

## Deploy (tethered)

Use the deploy script (example: `/tmp/opencode/deploy6g.py` in this workspace). It stages the pack and resident over SCSI op 1/2/3, patches Home vtable hooks, registers icons, and ejects.

```sh
python3 deploy6g.py full
```

Expected: `payload_entry rc=0`, hooks PATCHED, bitmap cache shows new icon entries, `eject rc=0`.

## Test

1. After eject, the iPod should return to Home and show **Blue** (Calc) and **Cyan** (Marker) icons.
2. Tap **Blue** - the resident-drawn calculator UI should be visible on screen for a few seconds (repeated scanout blit to `0x0bf85280`), then return to Home.
3. Tap **Cyan** - marker/test app behavior (6G SBTesting dispatch test).

## Notes / Limits

- **No flash install**: do not attempt MSE/flash writes; flashing fails on this setup. This is tethered only.
- **No proper 6G GFX/screen compositor path**: display is a scanout-blit workaround. Touch-interactive calc is experimental and may be unstable.
- **Pack corruption**: OS may overwrite DRAM; pack is staged at `0x09500000` and calc draw path is resident-embedded to reduce corruption impact.
- If device crashes, reconnect USB, restore stock Home vtable slots if needed, and redeploy.
