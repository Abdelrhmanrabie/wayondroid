#include "rootless_prep.h"
#include "ext4_extract.h"
#include "gpu_path.h"
#include "../utils/vine_utils.h"
#include "../diagnostics/vulkan_probe.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vine::rootless {

namespace {

const char* const kStampVersion = "vine-rootfs 1";

bool fail(std::string* error, const std::string& what) {
    if (error) *error = what;
    return false;
}

bool fail_errno(std::string* error, const std::string& what) {
    return fail(error, what + ": " + strerror(errno));
}

// What the stamp records about the images a rootfs came from
std::string image_stamp(const Layout& l) {
    std::string s = std::string(kStampVersion) + "\n";
    for (const char* name : {"system.img", "vendor.img"}) {
        struct stat st{};
        if (stat((l.instance + "/" + name).c_str(), &st) != 0) continue;
        s += std::string(name) + " " + std::to_string((long long)st.st_size) + " " + std::to_string((long long)st.st_mtime) + "\n";
    }
    return s;
}

bool remove_if_exists(const std::string& path, std::string* error) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) return true;
    return remove_recursive(path) || fail(error, "could not remove " + path);
}

bool write_mode(const std::string& path, const std::string& text, mode_t mode, std::string* error) {
    if (!write_file_atomic(path, text, mode)) return fail(error, "could not write " + path);
    // init skips group/world-writable rc files whatever the umask did
    return chmod(path.c_str(), mode) == 0 || fail_errno(error, "chmod " + path);
}

bool copy_mode(const std::string& src, const std::string& dst, mode_t mode, std::string* error) {
    const std::string tmp = dst + ".tmp";
    if (!copy_file_sparse(src, tmp)) return fail(error, "could not copy " + src);
    if (chmod(tmp.c_str(), mode) != 0 || rename(tmp.c_str(), dst.c_str()) != 0) {
        unlink(tmp.c_str());
        return fail_errno(error, "install " + dst);
    }
    return true;
}

bool symlink_over(const std::string& target, const std::string& path, std::string* error) {
    unlink(path.c_str());
    return symlink(target.c_str(), path.c_str()) == 0 || fail_errno(error, "symlink " + path);
}

bool mkdirs_or_fail(const std::string& path, std::string* error) {
    return mkdirs(path) || fail(error, "could not create " + path);
}

// Text replace that does nothing when `from` is absent, so every call is safe on
// an image that does not carry the line.
void replace_once(std::string* text, const std::string& from, const std::string& to) {
    const size_t at = text->find(from);
    if (at != std::string::npos) text->replace(at, from.size(), to);
}

// init stops dead in post-fs-data on this guest: the last thing it logs is the
// keystore2 earlyBootEnded exec, then no service is ever started again (not even
// logd-reinit or zygote). Two things in that action can only hurt in a
// container. /data here is a userspace mount, not a block device: fscrypt
// ioctls on it come back ENOTSUP (the same "Operation not supported on
// transport endpoint" that restorecon and fchmodat already report), and an
// `mkdir ... encryption=Require` line whose directory does not exist yet goes
// through init's policy install, which is exactly the step the log stops at
// after the earlyBootEnded exec. There is no fscrypt key and no keymaster in
// this guest, so none of those policies can ever be used: they become
// encryption=None, and the properties region gets kmsg markers so the next
// bundle names the exact command if something still blocks.
std::string patch_init_rc_for_container(std::string text, bool vulkan) {
    if (text.find("wayondroid: post-fs-data") != std::string::npos) return text;
    size_t at = 0;
    while ((at = text.find(" encryption=Require", at)) != std::string::npos)
        text.replace(at, 19, " encryption=None");
    at = 0;
    while ((at = text.find(" encryption=DeleteIfNecessary", at)) != std::string::npos)
        text.replace(at, 29, " encryption=None");
    replace_once(&text, "\n    mark_post_data\n",
                 "\n    write /dev/kmsg \"wayondroid: post-fs-data entered\"\n"
                 "    mark_post_data\n");
    replace_once(&text, "\n    exec - system system -- /system/bin/vdc keymaster earlyBootEnded\n",
                 "\n"
                 "    write /dev/kmsg \"wayondroid: before exec keymaster earlyBootEnded\"\n"
                 "    exec - system system -- /system/bin/vdc keymaster earlyBootEnded\n"
                 "    write /dev/kmsg \"wayondroid: after exec keymaster earlyBootEnded\"\n");
    // SurfaceFlinger composes through Skia by default (SKIA_GL_THREADED), and
    // this image's SkiaGL crashes on Mali: a null vertex array inside
    // gl::VertexArray::detachBuffer, reached from GrGLBuffer::Make. The older
    // non-Skia GLES RenderEngine ("gles") draws with plain GL and never builds
    // a GrGLBuffer, so the code that dies is not on its path at all - while the
    // guest's buffers stay Vulkan-backed, which is what zero-copy needs.
    // The Vulkan backend is not an option here: this Android 13 branch has no
    // SKIA_VK in RenderEngine ("Unrecognized RenderEngineType skiavkthreaded").
    // Only set when the Vulkan capset is the one in use: with the GLES encoder
    // staged, SurfaceFlinger's GLES is gfxstream's own and already works.
    const char* backend_prop =
        gpu_path::stage_gles_encoder(vulkan) ? "" : "    setprop debug.renderengine.backend gles\n";
    replace_once(&text, "\n    load_persist_props\n",
                 "\n"
                 "    write /dev/kmsg \"wayondroid: before load_persist_props\"\n"
                 "    load_persist_props\n"
                 "    write /dev/kmsg \"wayondroid: after load_persist_props\"\n" +
                     std::string(backend_prop));
    replace_once(&text, "\n    trigger load_persist_props_action\n",
                 "\n"
                 "    write /dev/kmsg \"wayondroid: before trigger load_persist_props_action\"\n"
                 "    trigger load_persist_props_action\n"
                 "    write /dev/kmsg \"wayondroid: after trigger load_persist_props_action\"\n");
    replace_once(&text, "\n    restart apexd\n",
                 "\n"
                 "    write /dev/kmsg \"wayondroid: before restart apexd\"\n"
                 "    restart apexd\n"
                 "    write /dev/kmsg \"wayondroid: after restart apexd\"\n");
    replace_once(&text, "\non zygote-start && property:ro.crypto.state=unencrypted\n",
                 "\n"
                 "on zygote-start && property:ro.crypto.state=unencrypted\n"
                 "    write /dev/kmsg \"wayondroid: zygote-start (unencrypted)\"\n");
    replace_once(&text, "\non zygote-start && property:ro.crypto.state=unsupported\n",
                 "\non zygote-start && property:ro.crypto.state=unsupported\n"
                 "    write /dev/kmsg \"wayondroid: zygote-start (unsupported)\"\n");
    return text;
}

// `rc` with `option` added to `service`'s definition (after its
// backslash-continued first line); unchanged if it has no such service
std::string with_service_option(const std::string& rc, const std::string& service, const std::string& option) {
    const std::string head = "service " + service + " ";
    size_t at = rc.compare(0, head.size(), head) == 0 ? 0 : rc.find("\n" + head);
    if (at == std::string::npos) return rc;
    if (at) ++at;
    size_t end = rc.find('\n', at);
    while (end != std::string::npos && end > 0 && rc[end - 1] == '\\') end = rc.find('\n', end + 1);
    if (end == std::string::npos) return rc + "\n    " + option + "\n";
    return rc.substr(0, end + 1) + "    " + option + "\n" + rc.substr(end + 1);
}

// The rc that adapts init's services to an app sandbox
std::string rootless_rc(bool own_audio_hal, bool gpu, int ram_mb, const std::string& linkerconfig) {
    std::string rc =
        // lmkd needs PSI or memcg, both closed to apps: vine_lmkd kills
        // by system_server's priorities, within the instance's RAM
        "service lmkd /system/bin/vine_lmkd" + (ram_mb > 0 ? " --budget-mb " + std::to_string(ram_mb) : std::string()) + "\n"
        "    class core\n"
        "    user lmkd\n"
        "    group lmkd system readproc\n"
        "    capabilities DAC_OVERRIDE KILL IPC_LOCK SYS_NICE SYS_RESOURCE\n"
        "    socket lmkd seqpacket+passcred 0660 system system\n"
        "    task_profiles ServiceCapacityLow\n"
        "    override\n"
        "\n"
        // No keychords: init would open the input FIFOs and block until
        // the hwcomposer writes one
        "service bugreport /system/bin/dumpstate -d -p -z\n"
        "    oneshot\n"
        "    disabled\n"
        "    override\n"
        "\n"
        // Waydroid's statsd can't find libstatssocket (APEX library
        // namespaces) and would restart every few seconds (init.rc
        // starts it by name, so `disabled` alone is not enough)
        "service statsd /apex/com.android.os.statsd/bin/statsd\n"
        "    class main\n"
        "    disabled\n"
        "    oneshot\n"
        "    override\n"
        "\n"
        // mdnsd is network discovery with nothing to discover in a container,
        // and it is the one guest process that trips tawcroot's fd numbering:
        // the engine hands out fds at or above its reserved floor (1000), mdnsd
        // puts one in FD_SET, and bionic's __FD_SET_chk aborts it (two
        // tombstones in the bundle, both __FD_SET_chk). The name resolves to a
        // stub that exits, so a client that asks init to start it gets a
        // service that is gone instead of one that aborts on every start.
        "service mdnsd /system/bin/sh -c \"exit 0\"\n"
        "    class main\n"
        "    user mdnsr\n"
        "    group inet\n"
        "    disabled\n"
        "    oneshot\n"
        "    override\n"
        "\n"
        // llvmpipe rasterizes in the drawing thread: with its own
        // rasterizer threads, now and then one runs a shader whose JIT
        // code was already released (SEGV_ACCERR in llvmpipe-N), which
        // takes SurfaceFlinger or an app down
        "on early-init\n"
        "    export LP_NUM_THREADS 0\n"
        // The audio HAL's libpulse takes PULSE_RUNTIME_PATH only when it
        // is its own and 0700, or it never connects to vine_pulse
        "    chown audioserver audio /run/user/1000/pulse\n"
        "    chmod 0700 /run/user/1000/pulse\n"
        // SurfaceFlinger's PDX display sockets live in /dev/socket/pdx/system/
        // vr/display, and init's socket creation binds the path without creating
        // the directory (init/util.cpp CreateSocket). On a device something else
        // makes that tree; here nothing does, so SF's bind fails, it never
        // registers with servicemanager, and system_server waits for it forever.
        "    mkdir /dev/socket/pdx 0771 system system\n"
        "    mkdir /dev/socket/pdx/system 0771 system system\n"
        "    mkdir /dev/socket/pdx/system/vr 0771 system system\n"
        "    mkdir /dev/socket/pdx/system/vr/display 0771 system graphics\n";
    if (!linkerconfig.empty()) {
        // First stage runs this on a real device and it writes
        // /linkerconfig/ld.config.txt, which tells the linker where vendor
        // libraries live. We start init at second stage, so nothing ever writes
        // it and every process logs "failed to find generated linker
        // configuration" - which for a vendor library like vulkan.gfxstream.so
        // is the difference between finding it and not. Run the image's own
        // binary, the same way first stage does, rather than writing a config by
        // hand.
        rc += "    exec - root root -- " + linkerconfig + " --target /linkerconfig\n";
    }
    if (gpu) {
        // gfxstream-vk talks to vine_kumquat over kumquat's socket
        rc += "    export VIRTGPU_KUMQUAT 1\n"
              "    export VIRTGPU_KUMQUAT_GPU_SOCKET /run/user/1000/kumquat-gpu-0\n";
    }
    rc += "\n"
        // Emulated storage without FUSE (libvine_vold_shim fakes vold's
        // FUSE mount): /data/media where FUSE and its pass-through would
        // be, before zygote forks apps that bind /mnt/user/0 onto /storage
        "on post-fs-data\n"
        "    mkdir /mnt/user/0 0710 shell everybody\n"
        "    mkdir /mnt/user/0/emulated 0700 root root\n"
        "    mkdir /mnt/pass_through/0 0710 root media_rw\n"
        "    mkdir /mnt/pass_through/0/emulated 0710 root media_rw\n"
        "    mount none /data/media /mnt/user/0/emulated bind rec\n"
        "    mount none /data/media /mnt/pass_through/0/emulated bind rec\n"
        "    mount none /mnt/user/0 /storage bind rec\n"
        "\n"
        // The engine's boot signal, in its /run/user/1000
        "on property:sys.boot_completed=1\n"
        "    write /run/user/1000/boot_completed 1\n";
    if (own_audio_hal) {
        // The image's audio HAL service is 32-bit only; its 64-bit
        // implementations are served by our passthrough service
        rc += "\n"
              "service vendor.audio-hal /vendor/bin/hw/vine_hal_service "
              "android.hardware.audio@4.0::IDevicesFactory android.hardware.audio.effect@4.0::IEffectsFactory\n"
              "    class hal\n"
              "    user audioserver\n"
              "    group audio camera drmrpc inet media mediadrm net_bt net_bt_admin net_bw_acct wakelock context_hub\n"
              "    capabilities BLOCK_SUSPEND SYS_NICE\n"
              "    onrestart restart audioserver\n"
              "    override\n";
    }
    return rc;
}

// What Waydroid's host writes with no GPU device: software GLES (ANGLE on
// lavapipe) over memfd-backed gralloc buffers. With the GPU, ANGLE runs
// on gfxstream-vk and gralloc hands out host ColorBuffers. gralloc "vine"
// (not "default") makes the hwcomposer pass buffers on by handle over
// android_wlegl, so frames stay on the GPU. zygote must not preload the
// driver, or its kumquat socket leaks into every fork and zygote's fd
// check aborts.
std::string waydroid_prop(int dpi, bool gpu, const std::string& egl_driver, const std::string& vulkan_driver) {
    // With the gfxstream EGL driver the host serves the GLES capset only, so a
    // guest pointed at a Vulkan HAL would find nothing there: leave
    // ro.hardware.vulkan unset and let apps fall back to GLES.
    const bool gles_host = gpu && egl_driver == "gfxstream";
    return std::string(gpu ? "ro.hardware.gralloc=vine\n" : "ro.hardware.gralloc=default\n") +
           "ro.hardware.egl=" + egl_driver + "\n" +
           (gles_host ? "ro.vendor.vine.gpu=1\nro.zygote.disable_gl_preload=true\n"
                      : (gpu ? "ro.hardware.vulkan=gfxstream\nro.vendor.vine.gpu=1\nro.zygote.disable_gl_preload=true\n"
                             : (vulkan_driver.empty() ? "" : "ro.hardware.vulkan=" + vulkan_driver + "\n"))) +
           "sys.use_memfd=true\n"
           // Codec2 takes linear buffers from DMA-BUF heaps, which apps
           // can't open: gralloc blobs instead (ION | BUFFERQUEUE | BLOB)
           "debug.stagefright.c2-poolmask=851968\n"
           // The phone's own volume sets the loudness; a guest volume
           // below max only attenuates twice
           "ro.config.media_vol_default=15\n"
           "ro.opengles.version=196610\n"
           "ro.sf.lcd_density=" + std::to_string(dpi) + "\n"
           "waydroid.background_start=false\n"
           "waydroid.stub_sensors_hal=1\n";
}

// True for a 32-bit ELF file
// java.io.DataOutputStream's writeUTF / writeInt
void put_utf(std::string& out, const std::string& s) {
    out += char(s.size() >> 8);
    out += char(s.size() & 0xff);
    out += s;
}

void put_int(std::string& out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out += char((v >> shift) & 0xff);
}

} // namespace

// The fake eth0's static configuration, in IpConfigStore's format:
// EthernetTracker brings eth0 up with it, no DHCP needed.
std::string ethernet_ipconfig() {
    std::string out;
    put_int(out, 3);
    put_utf(out, "ipAssignment");
    put_utf(out, "STATIC");
    put_utf(out, "linkAddress");
    put_utf(out, "10.0.2.15");
    put_int(out, 24);
    put_utf(out, "gateway");
    put_int(out, 0); // default route
    put_int(out, 1);
    put_utf(out, "10.0.2.2");
    for (const char* dns : {"8.8.8.8", "1.1.1.1"}) {
        put_utf(out, "dns");
        put_utf(out, dns);
    }
    put_utf(out, "proxySettings");
    put_utf(out, "NONE");
    put_utf(out, "id");
    put_utf(out, "eth0");
    put_utf(out, "eos");
    return out;
}

namespace {

bool is_elf32(const std::string& path) {
    const auto head = read_file_prefix(path, 5);
    return head && head->size() == 5 && head->compare(0, 4, "\x7f" "ELF") == 0 && (*head)[4] == 1;
}

// The HAL a vendor service binary serves, from its name:
// android.hardware.media.omx@1.0-service -> android.hardware.media.omx
std::string hal_of_binary(const std::string& path) {
    std::string base = path.substr(path.rfind('/') + 1);
    const size_t at = base.find('@');
    if (at != std::string::npos) return base.substr(0, at);
    const size_t svc = base.find("-service");
    return svc == std::string::npos ? base : base.substr(0, svc);
}

// The manifest without the <hal> entries named `hal`
std::string drop_manifest_hal(const std::string& xml, const std::string& hal) {
    std::string out;
    size_t pos = 0;
    for (;;) {
        const size_t start = xml.find("<hal", pos);
        if (start == std::string::npos) break;
        const size_t end = xml.find("</hal>", start);
        if (end == std::string::npos) break;
        const size_t stop = end + 6;
        const std::string block = xml.substr(start, stop - start);
        const bool drop = block.find("<name>" + hal + "</name>") != std::string::npos;
        size_t line_start = start;
        while (line_start > pos && (xml[line_start - 1] == ' ' || xml[line_start - 1] == '\t')) --line_start;
        out += xml.substr(pos, (drop ? line_start : stop) - pos);
        pos = stop;
        if (drop && pos < xml.size() && xml[pos] == '\n') ++pos;
    }
    return out + xml.substr(pos);
}

bool drop_vendor_hals(const std::string& R, const std::vector<std::string>& hals, std::string* error);

// Services the host can't run (32-bit only binaries, e.g. mediaserver and
// the omx HAL): their rc files go, and for vendor HALs their VINTF entries
// too, so nothing waits for them (system_server waits forever for a
// declared IOmxStore) and init does not restart them over and over.
// `keep` is served by our own service instead.
bool drop_32bit_services(const std::string& R, const std::string& keep, std::string* error) {
    std::vector<std::string> hals;
    for (const char* dir : {"/system/etc/init", "/vendor/etc/init"}) {
    const bool vendor = dir[1] == 'v';
    const std::string init_dir = R + dir;
    if (DIR* d = opendir(init_dir.c_str())) {
        std::vector<std::string> rcs;
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.size() > 3 && n.compare(n.size() - 3, 3, ".rc") == 0) rcs.push_back(n);
        }
        closedir(d);
        for (const auto& n : rcs) {
            const std::string rc = init_dir + "/" + n;
            bool any = false, all32 = true;
            std::vector<std::string> rc_hals;
            for (const auto& line : split_lines(read_file(rc).value_or(""))) {
                char name[128], bin[256];
                if (sscanf(line.c_str(), " service %127s %255s", name, bin) != 2) continue;
                any = true;
                if (!is_elf32(R + bin)) {
                    all32 = false;
                    continue;
                }
                const std::string hal = hal_of_binary(bin);
                if (hal == keep) all32 = false;
                else rc_hals.push_back(hal);
            }
            if (!any || !all32) continue;
            if (unlink(rc.c_str()) != 0) return fail_errno(error, "remove " + rc);
            if (vendor) hals.insert(hals.end(), rc_hals.begin(), rc_hals.end());
        }
    }
    }
    return drop_vendor_hals(R, hals, error);
}

// Removes HALs from the vendor VINTF manifests
bool drop_vendor_hals(const std::string& R, const std::vector<std::string>& hals, std::string* error) {
    if (hals.empty()) return true;
    const std::string vintf = R + "/vendor/etc/vintf";
    std::vector<std::string> manifests = {vintf + "/manifest.xml"};
    if (DIR* d = opendir((vintf + "/manifest").c_str())) {
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.') manifests.push_back(vintf + "/manifest/" + e->d_name);
        closedir(d);
    }
    for (const auto& m : manifests) {
        const auto xml = read_file(m);
        if (!xml) continue;
        std::string edited = *xml;
        for (const auto& hal : hals) edited = drop_manifest_hal(edited, hal);
        if (edited != *xml && !write_mode(m, edited, 0644, error)) return false;
    }
    return true;
}

// 64-bit-only zygote: the 64_32 one without its 32-bit secondary
std::string zygote64_rc(const std::string& zygote64_32) {
    const size_t at = zygote64_32.find("\nservice zygote_secondary");
    return at == std::string::npos ? zygote64_32 : zygote64_32.substr(0, at + 1);
}

} // namespace

Layout layout_for(const std::string& instance_path) {
    Layout l;
    l.instance = instance_path;
    l.work = instance_path + "/rootless";
    l.rootfs = l.work + "/rootfs";
    l.store = l.work + "/tawcroot";
    l.binderfs = l.work + "/binderfs";
    l.data = l.work + "/data";
    l.run = l.work + "/run";
    l.input = l.work + "/input";
    l.logs = l.work + "/logs";
    l.vinefb = instance_path + "/shared/vinefb";
    return l;
}

std::string props_64bit_only(const std::string& build_prop) {
    std::string out;
    size_t pos = 0;
    while (pos < build_prop.size()) {
        size_t nl = build_prop.find('\n', pos);
        const bool has_nl = nl != std::string::npos;
        std::string line = build_prop.substr(pos, has_nl ? nl - pos : std::string::npos);
        pos = has_nl ? nl + 1 : build_prop.size();
        const size_t eq = line.find('=');
        const std::string key = eq == std::string::npos ? "" : line.substr(0, eq);
        // ro.<partition>.product.cpu.abilist[32], partition in [a-z]*
        size_t p = 3;
        while (key.rfind("ro.", 0) == 0 && p < key.size() && key[p] >= 'a' && key[p] <= 'z') ++p;
        const std::string rest = key.rfind("ro.", 0) == 0 ? key.substr(p) : "";
        if (rest == ".product.cpu.abilist") line = key + "=arm64-v8a";
        else if (rest == ".product.cpu.abilist32") line = key + "=";
        else if (key == "ro.zygote") line = "ro.zygote=zygote64";
        out += line;
        if (has_nl) out += "\n";
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> parse_environ_rc(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> env;
    for (const auto& raw : split_lines(text)) {
        size_t a = raw.find_first_not_of(" \t");
        if (a == std::string::npos || raw.compare(a, 7, "export ") != 0) continue;
        a = raw.find_first_not_of(" \t", a + 7);
        if (a == std::string::npos) continue;
        const size_t b = raw.find_first_of(" \t", a);
        if (b == std::string::npos) continue;
        const size_t c = raw.find_first_not_of(" \t", b);
        if (c == std::string::npos) continue;
        const size_t d = raw.find_last_not_of(" \t");
        env.emplace_back(raw.substr(a, b - a), raw.substr(c, d + 1 - c));
    }
    return env;
}

bool extract_rootfs(const Layout& l, std::string* error) {
    const std::string stamp_path = l.work + "/rootfs.stamp";
    const std::string stamp = image_stamp(l);
    if (is_directory(l.rootfs) && read_file(stamp_path).value_or("") == stamp) return true;
    if (!is_regular_file(l.instance + "/system.img")) return fail(error, "this instance has no system.img");

    unlink(stamp_path.c_str());
    if (!remove_if_exists(l.rootfs, error) || !remove_if_exists(l.store, error) || !remove_if_exists(l.data, error)) return false;
    if (!mkdirs_or_fail(l.rootfs, error) || !mkdirs_or_fail(l.store, error)) return false;
    const std::string owners = l.store + "/owners";
    char err[512];
    if (vine_ext4_extract((l.instance + "/system.img").c_str(), l.rootfs.c_str(), owners.c_str(), err, sizeof err) != 0) {
        return fail(error, std::string("system.img: ") + err);
    }
    if (is_regular_file(l.instance + "/vendor.img")) {
        if (!mkdirs_or_fail(l.rootfs + "/vendor", error)) return false;
        if (vine_ext4_extract((l.instance + "/vendor.img").c_str(), (l.rootfs + "/vendor").c_str(), owners.c_str(), err, sizeof err) != 0) {
            return fail(error, std::string("vendor.img: ") + err);
        }
    }
    if (!is_regular_file(l.rootfs + "/system/bin/init")) return fail(error, "system.img is not a system-as-root image (no /system/bin/init)");
    return write_file_atomic(stamp_path, stamp) || fail(error, "could not write " + stamp_path);
}

// Libraries the guest's vendor namespace cannot see. Vendor code gets the
// LLNDK, not the system's own libraries, and libEGL dlopens the driver inside
// the sphal namespace: a driver that needs one of these loads there and
// nowhere else. That is not a slower guest, it is a guest that never boots -
// libEGL calls LOG_FATAL and takes SurfaceFlinger with it - so the driver is
// refused here, before it is chosen, and ANGLE keeps the guest booting.
std::string system_only_dependency(const std::string& path) {
    static const char* const kSystemOnly[] = {
        "libandroid.so", "libui.so", "libgui.so", "libbinder.so", "libutils.so",
        "libstagefright.so", "libmedia.so", "libcamera_client.so", "libnetd_client.so",
    };
    const std::string data = read_file(path).value_or("");
    // A soname lives in .dynstr, so a plain search over the file finds it, and a
    // false positive only costs the fallback.
    for (const char* name : kSystemOnly) {
        if (data.find(name) != std::string::npos) return name;
    }
    return std::string();
}

bool prepare_rootfs(const Layout& l, const PrepOptions& o, std::string* error) {
    const std::string& R = l.rootfs;

    // Flattened APEXes, where /apex/<name> is expected
    if (DIR* d = opendir((R + "/system/apex").c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            struct stat st{};
            const std::string link = R + "/apex/" + n;
            if (lstat(link.c_str(), &st) != 0 && symlink(("/system/apex/" + n).c_str(), link.c_str()) != 0) {
                closedir(d);
                return fail_errno(error, "symlink " + link);
            }
        }
        closedir(d);
    }

    if (!remove_if_exists(l.binderfs, error)) return false;
    for (const auto& dir : {l.binderfs, l.data, l.run, l.logs, l.instance + "/shared"}) {
        if (!mkdirs_or_fail(dir, error)) return false;
    }

    // What the host can do, in the log he shares: the ABI properties, the
    // kernel's own view, and why a 32-bit guest binary fails regardless.
    write_file(l.logs + "/host.txt", host_abi_report());

    // The previous boot's runtime state: the guest's /dev, tawcroot's
    // per-session store files (the ownership table stays), the boot signal
    for (const char* n : {"null", "zero", "random", "urandom", "kmsg"}) {
        const std::string p = R + "/dev/" + n;
        if (is_regular_file(p)) unlink(p.c_str());
    }
    for (const char* n : {"__properties__", "cgroup_info", ".booting", "socket", "pts", "input"}) {
        if (!remove_if_exists(R + "/dev/" + n, error)) return false;
    }
    for (const char* n : {"mounts", "mounts.event", "mnt", "cgroup", "cgroup.registry", "uts", "ids"}) {
        if (!remove_if_exists(l.store + "/" + n, error)) return false;
    }
    unlink((l.run + "/boot_completed").c_str());
    if (!write_file(R + "/dev/kmsg", "")) return fail(error, "could not create /dev/kmsg");

    // A host without AArch32 can't run the ROM's 32-bit ABIs: present it
    // as 64-bit only, like the host
    const std::string hal_service = o.lib_dir + "/libvine_hal_service.so";
    // Only for images whose audio HAL service is 32-bit (64_32 builds;
    // waydroid_arm64_only ships a 64-bit one)
    const bool own_audio_hal = !o.host_has_32bit && is_regular_file(hal_service) &&
                               is_elf32(R + "/vendor/bin/hw/android.hardware.audio.service");
    if (!o.host_has_32bit) {
        for (const char* f : {"/system/build.prop", "/vendor/build.prop", "/vendor/odm/etc/build.prop"}) {
            const auto text = read_file(R + f);
            if (!text) continue;
            const std::string edited = props_64bit_only(*text);
            if (edited != *text && !write_mode(R + f, edited, 0644, error)) return false;
        }
        // init imports /init.${ro.zygote}.rc, so the file sits at the root on
        // the Android 10 layout and under system/etc/init/hw on 13+
        std::string rc_dir;
        for (const char* d : {"/system/etc/init/hw", ""}) {
            const std::string base = R + d;
            if (is_regular_file(base + "/init.zygote64_32.rc") || is_regular_file(base + "/init.zygote64.rc")) {
                rc_dir = base;
                break;
            }
        }
        if (rc_dir.empty()) return fail(error, "the image has neither init.zygote64.rc nor init.zygote64_32.rc");
        if (!is_regular_file(rc_dir + "/init.zygote64.rc")) {
            const auto z6432 = read_file(rc_dir + "/init.zygote64_32.rc");
            if (!z6432) return fail(error, "init.zygote64_32.rc is not readable in " + rc_dir);
            if (!write_mode(rc_dir + "/init.zygote64.rc", zygote64_rc(*z6432), 0644, error)) return false;
        }
        if (own_audio_hal && !copy_mode(hal_service, R + "/vendor/bin/hw/vine_hal_service", 0755, error)) return false;
        if (!drop_32bit_services(R, own_audio_hal ? "android.hardware.audio.service" : "", error)) return false;
    }
    // waydroid_arm64_only declares the omx HAL but has no service for it:
    // mediaserver then waits for IOmx forever, and with it everything that
    // lists codecs (MediaProvider never comes up, ringtones hang Settings)
    if (!is_regular_file(R + "/vendor/bin/hw/android.hardware.media.omx@1.0-service") &&
        !drop_vendor_hals(R, {"android.hardware.media.omx"}, error))
        return false;
    // Android 10's linker reads its namespaces from /linkerconfig/ld.config.txt,
    // which the image's own linkerconfig step writes in first stage - and this
    // engine starts init at second stage, so nothing ever writes it. The 20 image
    // survives that because it ships a prebuilt linker.config.pb; the 17.1 image
    // has neither, only versioned sources under /system/etc.
    //
    // This is a hypothesis, not a requirement: if it cannot be staged, say what
    // was tried in the log and let init run. Only the images themselves being
    // unusable stops prep.
    {
        std::string notes;
        const std::string linker_dir = R + "/linkerconfig";
        if (!mkdirs(linker_dir)) notes += "cannot create " + linker_dir + "\n";
        const std::string linker_cfg = linker_dir + "/ld.config.txt";
        if (is_regular_file(linker_cfg)) {
            notes += "already there: " + linker_cfg + "\n";
        } else {
            std::string sdk;
            if (const auto bp = read_file(R + "/system/build.prop")) {
                const std::string key = "ro.build.version.sdk=";
                const size_t at = bp->find(key);
                if (at != std::string::npos) {
                    size_t nl = bp->find('\n', at);
                    if (nl == std::string::npos) nl = bp->size();
                    sdk = bp->substr(at + key.size(), nl - (at + key.size()));
                }
            }
            notes += "sdk: " + (sdk.empty() ? std::string("(not found)") : sdk) + "\n";
            std::vector<std::string> candidates;
            if (!sdk.empty()) candidates.push_back("/system/etc/ld.config." + sdk + ".txt");
            candidates.push_back("/system/etc/ld.config.txt");
            std::string source;
            for (const std::string& candidate : candidates) {
                const bool there = is_regular_file(R + candidate);
                notes += "candidate " + candidate + (there ? ": found" : ": missing") + "\n";
                if (there && source.empty()) source = candidate;
            }
            if (!source.empty()) {
                std::string why;
                if (copy_mode(R + source, linker_cfg, 0644, &why)) {
                    notes += "staged " + source + " as " + linker_cfg + "\n";
                } else {
                    notes += "could not stage " + source + ": " + why + "\n";
                }
            }
        }
        const std::string vndk = R + "/system/etc/ld.config.vndk_lite.txt";
        const std::string vndk_dst = linker_dir + "/ld.config.vndk_lite.txt";
        if (!is_regular_file(vndk)) {
            notes += "no " + vndk + "\n";
        } else if (is_regular_file(vndk_dst)) {
            notes += "already there: " + vndk_dst + "\n";
        } else {
            std::string why;
            if (copy_mode(vndk, vndk_dst, 0644, &why)) {
                notes += "staged " + vndk + "\n";
            } else {
                notes += "could not stage " + vndk + ": " + why + "\n";
            }
        }
        // Best effort: the log screen shows it, and nothing depends on it.
        write_file(l.logs + "/linker-config.txt", notes);
    }
    // /linkerconfig is where first stage writes ld.config.txt, and this image
    // ships it as an empty directory. An extraction that only creates the
    // directories it has files for can drop an empty one, and then the guest's
    // linkerconfig has nowhere to write: it says nothing and exits 0.
    if (!mkdirs(R + "/linkerconfig") || !mkdirs(R + "/linkerconfig/bootstrap"))
        return fail(error, "could not create " + R + "/linkerconfig");

    // init parses /system/etc/init/hw/init.rc and only that. LineageOS 20 has the
    // file; Waydroid's Android 10 images keep the same file at the image root as
    // /init.rc with no hw/ directory, so a 17.1 init would parse nothing at all.
    {
        const std::string hw_init = R + "/system/etc/init/hw/init.rc";
        if (!is_regular_file(hw_init) && is_regular_file(R + "/init.rc")) {
            std::string why;
            if (!mkdirs(R + "/system/etc/init/hw") || !copy_mode(R + "/init.rc", hw_init, 0644, &why)) {
                // Optional, like the linker config: record it and carry on.
                if (FILE* f = fopen((l.logs + "/init-rc.txt").c_str(), "w")) {
                    fputs(("could not stage " + hw_init + ": " + why + "\n").c_str(), f);
                    fclose(f);
                }
            }
        }
    }
    // The guest's own init.rc, made container-safe (see
    // patch_init_rc_for_container). Best effort: an image whose init.rc we cannot
    // rewrite still boots, it just stops where it stops, so a failure is recorded
    // in the logs rather than taking the instance down.
    {
        const std::string hw_init = R + "/system/etc/init/hw/init.rc";
        const std::string note = l.logs + "/init-rc.txt";
        if (const auto text = read_file(hw_init)) {
            const std::string patched = patch_init_rc_for_container(*text, o.vulkan);
            const bool changed = patched != *text;
            const bool marked = text->find("wayondroid: post-fs-data") != std::string::npos;
            std::string why;
            const bool written = !changed || write_mode(hw_init, patched, 0644, &why);
            if (FILE* f = fopen(note.c_str(), "a")) {
                if (written) {
                    fprintf(f, "%s %s\n", changed ? "patched" : (marked ? "already patched" : "nothing to patch"),
                            hw_init.c_str());
                } else {
                    fprintf(f, "could not patch %s: %s\n", hw_init.c_str(), why.c_str());
                }
                fclose(f);
            }
        }
    }
    // SurfaceFlinger registers itself as an AIDL service, and init only knows a
    // service answers to `aidl/SurfaceFlinger` when its rc says so. This image's
    // surfaceflinger.rc carries the service and its three pdx sockets but no
    // interface line, so every `ctl.interface_start aidl/SurfaceFlinger` from
    // servicemanager comes back "Could not find 'aidl/SurfaceFlinger'" (error
    // 0x20) and the lazy start never happens.
    {
        const std::string sf_rc = R + "/system/etc/init/surfaceflinger.rc";
        if (const auto text = read_file(sf_rc)) {
            if (text->find("interface aidl SurfaceFlinger") == std::string::npos) {
                const std::string patched =
                    with_service_option(*text, "surfaceflinger", "interface aidl SurfaceFlinger");
                std::string why;
                if (patched != *text && !write_mode(sf_rc, patched, 0644, &why)) {
                    if (FILE* f = fopen((l.logs + "/init-rc.txt").c_str(), "a")) {
                        fprintf(f, "could not add the SurfaceFlinger interface line: %s\n", why.c_str());
                        fclose(f);
                    }
                }
            }
        }
    }
    if (!copy_mode(o.lib_dir + "/libvine_lmkd.so", R + "/system/bin/vine_lmkd", 0755, error)) return false;    // vold mounts emulated storage only through FUSE: the shim fakes that
    // part over the binds vine-rootless.rc makes
    const std::string vold_rc = R + "/system/etc/init/vold.rc";
    if (const auto text = read_file(vold_rc)) {
        if (!mkdirs_or_fail(R + "/system/lib64", error) ||
            !copy_mode(o.lib_dir + "/libvine_vold_shim.so", R + "/system/lib64/libvine_vold_shim.so", 0644, error) ||
            (text->find("libvine_vold_shim") == std::string::npos &&
             !write_mode(vold_rc, with_service_option(*text, "vold", "setenv LD_PRELOAD /system/lib64/libvine_vold_shim.so"), 0644, error)))
            return false;
    }
    // The padded gralloc takes gralloc.default's place (the hwcomposer and
    // Mesa tell gralloc kinds apart by ro.hardware.gralloc) and loads it
    // under another name
    const std::string hw = R + "/vendor/lib64/hw";
    if (is_regular_file(hw + "/gralloc.default.so") && !is_regular_file(hw + "/gralloc.default_real.so") &&
        rename((hw + "/gralloc.default.so").c_str(), (hw + "/gralloc.default_real.so").c_str()) != 0)
        return fail_errno(error, "rename gralloc.default.so");
    if (is_regular_file(hw + "/gralloc.default_real.so") &&
        !copy_mode(o.lib_dir + "/libvine_gralloc.so", hw + "/gralloc.default.so", 0644, error))
        return false;
    // $R/product is an absolute symlink, its files are in system/product
    std::string linkerconfig;
    for (const char* c : {"/system/bin/bootstrap/linkerconfig", "/system/bin/linkerconfig"}) {
        if (is_regular_file(R + c)) {
            linkerconfig = c;
            break;
        }
    }
    const std::string product_init = R + "/system/product/etc/init";
    if (!mkdirs_or_fail(product_init, error) || !write_mode(product_init + "/vine-rootless.rc", rootless_rc(own_audio_hal, o.gpu, o.ram_mb, linkerconfig), 0644, error)) return false;
    // What this image actually ships, not what the newest one does. Waydroid's
    // Android 10 images (lineage 17.1) carry Mesa's GLES in
    // /vendor/lib64/egl/libGLES_mesa.so and no ANGLE, and their vendor image has
    // no Vulkan ICD at all: the properties written for LineageOS 20 would point
    // the guest at drivers that are not there, and GL would never come up.
    // Stage the GPU pieces BEFORE deciding what to tell the guest. The props are
    // read by the guest's init long before anything else, so a prop that names a
    // library we did not actually place is worse than no GPU at all: libvulkan
    // finds no HAL, SurfaceFlinger dies at init, and the log says nothing about
    // why. Whatever happens below, the props describe what is on disk.
    bool gpu_vulkan = false, gpu_gralloc = false;
    if (o.gpu) {
        // The GPU server builds its renderer in this process and, in one run,
        // never came back from it. This probe walks the same Vulkan steps here,
        // with a deadline, and says which call it reaches: a driver that cannot
        // make an instance in this process is a different problem from a
        // renderer sequence that hangs after a working one.
        write_file(l.logs + "/vulkan-probe.txt", vulkan_probe(20000));
        gpu_vulkan = copy_mode(o.lib_dir + "/libvine_vk_gfxstream.so", hw + "/vulkan.gfxstream.so", 0644, error);
        if (!gpu_vulkan) return false;
        gpu_gralloc = copy_mode(o.lib_dir + "/libvine_gralloc.so", hw + "/gralloc.vine.so", 0644, error);
        if (!gpu_gralloc) return false;
    }
    // Only a complete GPU path may claim one: the Vulkan HAL and the gralloc that
    // hands out kumquat's buffers are both required.
    const bool gpu_ready = o.gpu && gpu_vulkan && gpu_gralloc;

    // Which EGL driver first depends on whether the GPU path is in use. With it,
    // ANGLE on gfxstream-vk is both the fast path and the only correct one: its
    // windows get host ColorBuffers, with no surface insets to mishandle. Without
    // it, ANGLE runs on lavapipe and pays GLES -> Vulkan -> CPU for every draw,
    // and shears every surface that has insets, which is most system dialogs; the
    // image's own Mesa draws those correctly and is the faster software path
    // (waydroid/android_hardware_waydroid behaviour, mirrored here).
    // The guest half of EglOnEgl: gfxstream's own GLES encoder, built next to the
    // host backend. When it is there the guest's EGL is gfxstream's, and its GLES
    // calls are forwarded to the host's GLES - the path that is mature on every
    // driver. ANGLE on the guest's Vulkan HAL stays as the fallback, because that
    // one has to go through the host's Vulkan and its compositor.
    bool gfxstream_egl = false;
    std::string gfxstream_refused;
    if (o.gpu && gpu_path::stage_gles_encoder(o.vulkan)) {
        for (const char* candidate : {"libEGL_gfxstream.so", "libEGL_emulation.so"}) {
            const std::string from = o.lib_dir + "/" + candidate;
            if (!is_regular_file(from)) continue;
            if (const std::string bad = system_only_dependency(from); !bad.empty()) {
                gfxstream_refused = candidate + std::string(" needs ") + bad +
                                    ", which the vendor namespace cannot see";
                continue;
            }
            // EGL without a GLES encoder is a black screen with no log line, so
            // the EGL driver only counts when the GLES2 encoder is there too.
            // GLES1 is optional: the same encoder source built separately, and
            // only old apps load it.
            std::string gles2_from;
            for (const char* gles : {"libGLESv2_gfxstream.so", "libGLESv2_enc.so"}) {
                const std::string g = o.lib_dir + "/" + gles;
                if (is_regular_file(g)) { gles2_from = g; break; }
            }
            if (gles2_from.empty()) continue;
            if (!mkdirs_or_fail(R + "/vendor/lib64/egl", error) ||
                !copy_mode(from, R + "/vendor/lib64/egl/libEGL_gfxstream.so", 0644, error) ||
                !copy_mode(gles2_from, R + "/vendor/lib64/egl/libGLESv2_gfxstream.so", 0644, error))
                return false;
            std::string gles1_from;
            for (const char* gles : {"libGLESv1_CM_gfxstream.so", "libGLESv1_CM_enc.so"}) {
                const std::string g = o.lib_dir + "/" + gles;
                if (!is_regular_file(g)) continue;
                if (!copy_mode(g, R + "/vendor/lib64/egl/libGLESv1_CM_gfxstream.so", 0644, error))
                    return false;
                gles1_from = g;
                break;
            }
            // The driver does not only link the encoders, it also asks for them
            // by name at eglInitialize: libGLESv1_CM_emulation.so and
            // libGLESv2_emulation.so. Without the gles1 one eglInitialize fails
            // outright ("Failed to load gles1 iface"), which is a black screen
            // and a SurfaceFlinger that never comes up.
            //
            // Where those names go is /vendor/lib64, not next to the driver and
            // not /system/lib64/egl: the driver is loaded in the sphal namespace,
            // which reaches /vendor/lib64 and not /system ("needed or dlopened by
            // libEGL_gfxstream.so is not accessible for the namespace sphal"),
            // and the bare name it asks for is looked up in that namespace's
            // search path rather than in the driver's own directory.
            //
            // And they are links, not copies. The loader recognises a file it
            // already has by its real path and hands back the library it loaded
            // for the driver, so init_emul_gles comes from the copy inside the
            // driver's own group, which can reach getEGLThreadInfo(). A second
            // copy is a second library that has to resolve those symbols by
            // itself, and that is where it stops ("cannot locate symbol
            // getEGLThreadInfo").
            if (!symlink_over("/vendor/lib64/egl/libGLESv2_gfxstream.so",
                              R + "/vendor/lib64/libGLESv2_emulation.so", error))
                return false;
            if (!gles1_from.empty() &&
                !symlink_over("/vendor/lib64/egl/libGLESv1_CM_gfxstream.so",
                              R + "/vendor/lib64/libGLESv1_CM_emulation.so", error))
                return false;
            gfxstream_egl = true;
            break;
        }
    }
    std::vector<const char*> egl_order =
        gpu_ready ? std::vector<const char*>{"angle", "swiftshader", "mesa"}
                  : std::vector<const char*>{"mesa", "swiftshader", "angle"};
    if (gfxstream_egl) egl_order.insert(egl_order.begin(), "gfxstream");
    std::string egl_driver;
    for (const char* candidate : egl_order) {
        const std::string name = std::string("libEGL_") + candidate + ".so";
        if (is_regular_file(R + "/vendor/lib64/egl/" + name) || is_regular_file(R + "/system/lib64/egl/" + name)) {
            egl_driver = candidate;
            break;
        }
    }
    if (egl_driver.empty()) egl_driver = "angle";
    std::string vulkan_driver;
    if (!gpu_ready && (is_regular_file(hw + "/vulkan.lvp.so") || is_regular_file(R + "/system/lib64/hw/vulkan.lvp.so"))) {
        vulkan_driver = "lvp";
    }
    const std::string gralloc_driver = gpu_ready ? "vine" : "default";
    if (!write_mode(R + "/vendor/waydroid.prop", waydroid_prop(o.dpi, gpu_ready, egl_driver, vulkan_driver), 0644, error))
        return false;

    {
        // What the guest was actually given for graphics, read back from the
        // filesystem after staging: when the guest does not draw, the question is
        // always whether it is looking at our driver or at nothing.
        std::string g = "guest graphics wiring\n";
        g += "ro.hardware.egl     = " + egl_driver + "\n";
        g += std::string("guest egl encoder   = ") +
             (gfxstream_egl ? "staged, the guest's GLES runs on the host's GLES"
                            : (gfxstream_refused.empty()
                                   ? "not built, the guest stays on ANGLE over the host's Vulkan"
                                   : "refused (" + gfxstream_refused +
                                         "), the guest stays on ANGLE over the host's Vulkan")) + "\n";
        if (gfxstream_egl) {
            for (const char* f : {"/vendor/lib64/egl/libEGL_gfxstream.so",
                                  "/vendor/lib64/egl/libGLESv2_gfxstream.so",
                                  "/vendor/lib64/egl/libGLESv1_CM_gfxstream.so"}) {
                g += std::string("  ") + f + (is_regular_file(R + f) ? "  present" : "  missing") + "\n";
            }
        }
        g += "ro.hardware.vulkan  = " + std::string(gpu_ready ? "gfxstream" : (vulkan_driver.empty() ? "(unset)" : vulkan_driver)) + "\n";
        g += "ro.hardware.gralloc = " + gralloc_driver + "\n";
        if (o.gpu && !gpu_ready) g += "gpu requested but not staged: the guest is told to use the software path\n";
        for (const char* f : {"/vendor/lib64/hw/vulkan.gfxstream.so", "/vendor/lib64/hw/gralloc.vine.so",
                              "/vendor/lib64/hw/gralloc.default.so", "/vendor/lib64/hw/gralloc.default_real.so",
                              "/vendor/lib64/egl/libEGL_angle.so", "/vendor/lib64/egl/libEGL_mesa.so",
                              "/vendor/lib64/egl/libEGL_swiftshader.so", "/vendor/lib64/hw/vulkan.lvp.so"}) {
            g += std::string(f) + (is_regular_file(R + f) ? "  present" : "  missing") + "\n";
        }
        // The guest's libvulkan reads these first; anything in here that is not
        // our HAL wins over ro.hardware.vulkan.
        const std::string icd = R + "/vendor/etc/vulkan/icd.d";
        if (DIR* d = opendir(icd.c_str())) {
            g += icd + "\n";
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n == "." || n == "..") continue;
                g += "  " + n + "\n";
            }
            closedir(d);
        } else {
            g += icd + "  (absent)\n";
        }
        write_file(l.logs + "/gpu.txt", g);
    }

    // The image defines the composer service twice: once in the vendor rc, once
    // in init.waydroid.rc with --desktop_file_hint. init keeps whichever it parses
    // first and logs the other as an ignored duplicate, so which definition runs
    // is arbitrary. The Waydroid one is the one that has been winning; make that
    // deterministic by dropping the vendor duplicate.
    if (is_regular_file(R + "/system/etc/init/init.waydroid.rc") &&
        is_regular_file(R + "/vendor/etc/init/android.hardware.graphics.composer@2.1-service.rc")) {
        if (!remove_if_exists(R + "/vendor/etc/init/android.hardware.graphics.composer@2.1-service.rc", error)) return false;
    }

    // A first boot has no app ops recorded, and LineageOS 20's SystemUI
    // then crashes on getPackagesForOps() returning null. Seed one that
    // persists: SYSTEM_ALERT_WINDOW allowed for the system package.
    const std::string appops = l.data + "/system/appops.xml";
    if (!path_exists(appops)) {
        if (!mkdirs_or_fail(l.data + "/system", error)) return false;
        if (!write_file(appops,
                        "<?xml version='1.0' encoding='utf-8' standalone='yes' ?>\n<app-ops v=\"1\">\n<pkg n=\"android\">\n"
                        "<uid n=\"1000\">\n<op n=\"24\" m=\"0\" />\n</uid>\n</pkg>\n</app-ops>\n")) {
            return fail(error, "could not write " + appops);
        }
    }

    // Read from the tethering apex's dir, migrated from the legacy one
    for (const char* dir : {"/misc/ethernet", "/misc/apexdata/com.android.tethering/misc/ethernet"}) {
        const std::string d = l.data + dir;
        if (!mkdirs_or_fail(d, error) || !write_mode(d + "/ipconfig.txt", ethernet_ipconfig(), 0644, error)) return false;
    }

    // libbinder access()es the driver before opening it
    for (const char* b : {"binder", "hwbinder", "vndbinder"}) {
        if (!symlink_over(std::string("binderfs/") + b, R + "/dev/" + b, error)) return false;
    }
    // What first-stage init would have created; /dev/input empty for the
    // hwcomposer's FIFOs
    for (const char* d : {"/dev/socket", "/dev/pts", "/dev/input", "/mnt/vendor", "/mnt/product", "/run/user/1000"}) {
        if (!mkdirs_or_fail(R + d, error)) return false;
    }
    return mkdirs_or_fail(l.run + "/pulse", error);
}

} // namespace vine::rootless
