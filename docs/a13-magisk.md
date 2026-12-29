# Android 13 with Magisk, trimmed

The `rom-a13-magisk` job in `.github/workflows/wayondroid-bench.yml` builds one
file: a `.vrom` holding LineageOS 20 (Android 13) for the rootless engine, with
the system image trimmed and Magisk injected into it. It replaced the two
Android 10 (`rom-a10`, `rom-a10-gpu`) jobs, which are gone.

Two tools do the work, and neither needs root or a mount - both edit the ext4
image with `debugfs(8)`, which is why this runs on a plain GitHub runner:

| tool | what it does |
| --- | --- |
| `rom/slim_a13.py` | deletes the paths below, then proves the boot path is still there |
| `rom/magisk_inject.py` | writes Magisk into the image, shrinks the ext4, packs the `.vrom` |
| `rom/check_vrom.py` | reads the packed `.vrom` back and checks both members against the manifest |

## Sizes, measured on the 20260927 VANILLA image

| | bytes | |
| --- | --- | --- |
| vanilla `system.img` | 1,633,239,040 | the fs is full: 2 free blocks, ~70 free inodes |
| `.vrom` with Magisk, untrimmed | 758,627,296 | the injector had to grow the fs to 1.8 GB to fit the payload |
| trimmed `system.img` | 1,343,066,112 | after the delete pass, before Magisk |
| `system.img` inside the new `.vrom` | 1,343,066,112 | Magisk fit in the freed space; no growth, then shrunk to the fs minimum |
| **`.vrom` with Magisk, trimmed** | **633,514,640** | 125 MB smaller than the untrimmed one (16.5%) |

320.2 MB of files come out (892 paths) and 125 MB comes off the download. The
difference is not a mistake: what is removed is mostly APKs, apexes and fonts,
and those are already packed tight enough that deflate had been squeezing them
about 2.3:1. Removing 320 MB of them removes 125 MB of the compressed file.

The shrink is best effort: `rom/magisk_inject.py` runs `e2fsck -f`, detaches the
image from any loop device, runs `resize2fs -M`, reads the resulting block count
back and checks the filesystem again - printing every command and its exit code.
If `resize2fs` refuses, the job keeps the trimmed size and carries on, and the
`.vrom` is about 290 MB bigger rather than the build failing.

## What goes, and why

| path | bytes | reason |
| --- | --- | --- |
| `system_ext/apex/com.android.vndk.v28` | 57,527,181 | VNDK for a vendor we do not have; ours is `ro.vndk.version=33` |
| `system_ext/apex/com.android.vndk.v29` | 67,354,092 | same |
| `system_ext/apex/com.android.vndk.v30` | 76,029,562 | same |
| `app/NfcNci` | 13,200,813 | no NFC radio |
| `app/SecureElement` | 168,350 | no embedded secure element |
| `app/SimAppDialog` | 381,555 | no SIM |
| `app/CompanionDeviceManager` | 2,017,718 | no Bluetooth to pair with |
| `app/PrintSpooler` | 1,099,019 | no printer |
| `app/PrintRecommendationService` | 148,305 | no printer |
| `priv-app/BuiltInPrintService` | 575,623 | no printer |
| `priv-app/MtpService` | 1,655,266 | no USB host to talk MTP to |
| `product/app/Aperture` | 10,100,202 | no camera |
| `product/app/Recorder` | 3,816,039 | no capture path worth the space |
| `system_ext/priv-app/EmergencyInfo` | 12,110,733 | no SIM to call from |
| `app/EasterEgg` | 5,194,200 | an easter egg |
| `app/BasicDreams` | 193,674 | daydream screensaver |
| `priv-app/LiveWallpapersPicker` | 4,755,575 | live wallpaper picker |
| `product/app/PhotoTable` | 549,322 | photo table daydream |
| `product/app/Backgrounds` | 4,430,436 | LineageOS wallpaper pack |
| `system_ext/priv-app/Seedvault` | 20,183,201 | backup app with no transport here |
| `fonts/NotoSerifCJK-Regular.ttc` | 24,774,996 | CJK serif; Arabic, Latin, Hebrew, Cyrillic, Greek and Devanagari stay |
| `fonts/NotoSansCJK-Regular.ttc` | 19,474,972 | CJK sans |
| `fonts/NotoColorEmojiLegacy.ttf` | 9,475,060 | pre-API-31 emoji font, superseded by `NotoColorEmoji.ttf` |

`rom/slim_a13.py` fails the job if any of these is gone afterwards:
`bin/linker64`, `build.prop`, `framework/framework.jar`, `framework/arm64/boot.art`,
`lib64/libc.so`, `apex/com.android.vndk.current`, `Settings`, `SystemUI`,
`TrebuchetQuickStep`, `PackageInstaller`, `DocumentsUI`, `webview.apk`,
`LatinIME.apk`, the Arabic and emoji fonts, `Roboto-Regular.ttf`.

## What stays on purpose

- **`product/app/webview` (184 MB).** It is the largest single file left and the
  largest single cut available, and about half the apps on the system crash
  without it. Replacing it with a smaller one is not an option: it is signed
  with the platform key. Leave it in unless the ROM is meant for one app.
- **Precompiled dex (`*/oat/`, 148 MB).** ART would rebuild it in `/data` on
  first run, so it can go, and it is roughly 55-60 MB off the `.vrom`. It also
  makes the first boot of every system app a dexopt instead of a load, which is
  the one change here that could turn a slow boot into a stalled one. It is not
  in the default list; add the `oat` directories to `PRUNE` if that trade is
  wanted.
- **The apps a person opens:** LatinIME (keyboard), Contacts, DeskClock, Etar,
  Gallery2, Jelly, Eleven, Settings, SystemUI, Trebuchet.
- **Telephony (`TeleService`, `Telecom`) and `ManagedProvisioning`.** They are
  14 MB and 6.8 MB of dead weight in a container, but the framework's
  `PhoneFactory` and device-policy paths reach into them at boot. Not worth a
  boot risk for 21 MB.
- **The vendor image.** Untouched: it is where the GPU work lives.

## Magisk: what is proven, and what is not

What goes in (the waydroid-magisk mechanism, which is the one known to work
inside Waydroid's LineageOS images):

- `/sbin` made a real directory (the image has it as a symlink to `/system/bin`,
  which magiskd refuses as its tmp dir), with `magisk` and its `su`,
  `resetprop` and `magiskpolicy` applets, and `/sbin/.magisk`;
- the payload and the official APK in `/system/etc/init/magisk/`, with
  `install.sh` filling `/data/adb` at every boot and `install-app.sh` installing
  the Magisk app once;
- `/system/etc/init/magisk.rc`, which init parses because it is a directory of
  rc files, running `magisk --post-fs-data`, `--service`, `--boot-complete` and
  `--zygote-restart` at the stages this ROM already has, as `u:r:su:s0`.

Checked offline, against the real images:

- the image's `plat_sepolicy.cil` has `(type su)`, `(roletype object_r su)`,
  `(allow init su (process (transition)))` and `(typepermissive su)`, so the
  label init runs Magisk under is reachable and unconfined;
- `/system/etc/init` is a real directory with 100-odd rc files, including
  Waydroid's own `init.waydroid.rc` in the same shape;
- magiskd from the APK is ELF64 PIE, interpreter `/system/bin/linker64`, and
  `liblog`, `libc`, `libm`, `libdl` are all in the image;
- `rom/magisk_inject.py` re-reads every path it wrote (73 checks: contents,
  modes, ownership, the symlinks, `/sbin` being a real directory), and
  `rom/check_vrom.py` reads the packed `.vrom` back and matches both members
  against the manifest.

Not proven, because it needs a phone: that init reaches `post-fs-data` in this
instance, that magiskd comes up, that `su -c id` answers root, and whether the
app's module overlay works - Magisk modules that replace files under `/system`
need bind mounts, and the rootless engine emulates mounts in userspace. Root and
the module *store* do not depend on that; overlaying a module onto `/system`
does, and it is the part most likely to disappoint. Zygisk is in the same
bucket: the app's toggle is there and the rc asks for the zygote restart, but
nothing here has proven the injection lands.

If Magisk turns out not to come up, the honest fallback is not a smaller Magisk:
it is this same image with `--seclabel` dropped and the rc's `exec` lines turned
into plain `service` blocks, which is a two-line change in `rom/magisk_inject.py`
(`MAGISK_RC`) and does not touch the trimming at all.

## Changing the balance

`PRUNE` at the top of `rom/slim_a13.py` is the whole policy: add a path with a
reason, run it with `--dry-run` to see what it would take, and the job prints
the same table every build. `rom/slim_a13.py --system images/system.img --shrink`
on its own reports what a shrink alone would save.
