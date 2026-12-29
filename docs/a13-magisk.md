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

## Magisk: what the first boot showed

The first build of this image booted - diagnostics said "reason: booted", no
tombstones, no ANR - with the GPU toggle off, and Magisk did not come up. The
guest's kmsg had three lines and nothing else:

```
init: Service 'exec 21 (/sbin/magisk --service)'  exited with status 255 ... 0.063s
init: Service 'exec 26 (/sbin/magisk --boot-complete)' exited with status 255 ... 0.043s
init: Service 'exec 27 (/system/bin/sh /system/etc/init/magisk/install-app.sh)' exited with status 255 ... 0.077s
```

255 in 43-77 ms is not a hang and not a seclabel denial. An init exec service
has no stdout and no stderr, so everything magisk said was dropped, and the
payload failed before it did anything.

What the evidence points at, in order of confidence:

1. **The trigger callbacks are not daemon starts.** The binary's own help lists
   `--[init trigger] callback on init triggers. Valid triggers: post-fs-data,
   service, boot-complete, zygote-restart` and separately
   `--daemon  manually start magisk daemon`. In a real boot magiskinit starts
   the daemon; nothing in this image runs magiskinit, so a callback that finds
   no daemon can only fail. The first build never tried `--daemon` at all.
2. **Even a started daemon needs a tmpfs and a mount namespace.** The binary
   carries `Start daemon on magisk tmpfs` and `The kernel does not support
   mount namespace`. This engine says of itself
   (`docs/tawcroot/overview.md:219`) that it does not provide pid, mount or user
   namespaces, and of `mount` (`docs/tawcroot/path-translation.md:626`, `:1012`)
   that mounts are path translations which "most will fail at the kernel layer"
   and that real filesystem mounts are unsupported.

If the second point holds, a genuinely full Magisk cannot work in this engine:
root and module overlays are the same mechanism, and it is the mechanism the
engine does not have. What can work is a root shell the app itself provides,
because the app already owns every file in the instance. That is the honest
answer to give, not a smaller Magisk that half works.

## What this build does about it

`/system/etc/init/magisk/boot.sh` now sits between init and every Magisk stage,
so the next run answers the question instead of raising it again:

- **Nothing is dropped.** Each stage's output goes to `/data/magisk-boot.log`,
  to `/dev/kmsg` (logd mirrors it into logcat as `kernel`), and to logcat
  directly through `/system/bin/log`, with a `MAGISK[<stage>]` prefix. The
  all-logs export already carries logcat, so the daemon's own words arrive.
- **It asks the two questions the daemon cannot answer for itself:** whether
  `unshare -m` works here and whether a tmpfs can be mounted, each logged with
  its exit code and its error.
- **It tries both entry points:** `magisk --post-fs-data`, then `magisk --path`
  and `-V` (which report the tmp path and whether a daemon answers), then
  `timeout 8 magisk --daemon`, then `--path` and `-V` again.
- **It exits 0 whatever happened,** with the real status in the log, so a
  Magisk problem no longer looks like an init failure.
- `install-app.sh` no longer sends `pm install`'s output to `/dev/null`; its
  error text is logged the same way.

What the next log will say, in the `MAGISK[...]` lines: `run /system/bin/toybox
unshare -m ... -> rc=`, `run /system/bin/toybox mount -t tmpfs ... -> rc=`, and
`run /sbin/magisk --daemon -> rc=`. Two non-zero probes and a 255 daemon is the
answer above, confirmed; a working `unshare` would mean the daemon can be
started and the rest is ordinary Magisk debugging.

### The other three failing services

`statsd` (exit 1), `exec 23 /system/bin/extra_free_kbytes.sh 8760` (exit 1) and
`logd-auditctl` (exit 1) are AOSP services, not ours, and the guest booted with
all three failing. `statsd` exits 1 when it cannot reach the linker config, and
this image ships no `/system/etc/ld.config*.txt` at all (checked in the vanilla
image, so it is not the trim). The other two write to `/proc/sys` and to the
audit netlink, which the container does not expose. None of them affect boot;
they are noise, and they stay.

## Changing the balance

`PRUNE` at the top of `rom/slim_a13.py` is the whole policy: add a path with a
reason, run it with `--dry-run` to see what it would take, and the job prints
the same table every build. `rom/slim_a13.py --system images/system.img --shrink`
on its own reports what a shrink alone would save.
