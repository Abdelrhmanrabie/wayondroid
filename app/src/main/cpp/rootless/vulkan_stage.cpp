#include "vulkan_stage.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vine::rootless {

const char* const kShellStagedVulkanDir = "/data/local/tmp/vkicd";

namespace {

bool ends_with(const std::string& s, const char* suffix) {
    const size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

bool read_file(const std::string& path, std::string* out) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 512 * 1024 * 1024) {
        close(fd);
        return false;
    }
    out->resize((size_t)st.st_size);
    size_t done = 0;
    while (done < out->size()) {
        const ssize_t n = read(fd, &(*out)[done], out->size() - done);
        if (n <= 0) {
            close(fd);
            return false;
        }
        done += (size_t)n;
    }
    close(fd);
    return true;
}

bool copy_file(const std::string& from, const std::string& to) {
    const int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    const int out = open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        close(in);
        return false;
    }
    char buf[64 * 1024];
    ssize_t n = 0;
    bool ok = true;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t written = 0;
        while (written < n) {
            const ssize_t w = write(out, buf + written, (size_t)(n - written));
            if (w <= 0) {
                ok = false;
                break;
            }
            written += w;
        }
        if (!ok) break;
    }
    if (n < 0) ok = false;
    close(in);
    if (close(out) != 0) ok = false;
    if (ok) chmod(to.c_str(), 0644);
    if (!ok) unlink(to.c_str());
    return ok;
}

bool exists(const std::string& path) { return access(path.c_str(), F_OK) == 0; }

bool readable(const std::string& path) { return access(path.c_str(), R_OK) == 0; }

std::vector<std::string> list_dir(const std::string& dir, const char* prefix, const char* suffix) {
    std::vector<std::string> names;
    DIR* d = opendir(dir.c_str());
    if (!d) return names;
    while (dirent* e = readdir(d)) {
        const std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        if (prefix && name.rfind(prefix, 0) != 0) continue;
        if (suffix && !ends_with(name, suffix)) continue;
        names.push_back(name);
    }
    closedir(d);
    return names;
}

// The library_path of a Vulkan ICD manifest. The files are small JSON objects;
// this reads the value of the one key that matters instead of pulling in a
// parser for a two-field document.
std::string icd_library_path(const std::string& json) {
    const std::string key = "\"library_path\"";
    size_t at = json.find(key);
    if (at == std::string::npos) return std::string();
    at = json.find(':', at);
    if (at == std::string::npos) return std::string();
    const size_t open_quote = json.find('"', at);
    if (open_quote == std::string::npos) return std::string();
    const size_t close_quote = json.find('"', open_quote + 1);
    if (close_quote == std::string::npos) return std::string();
    return json.substr(open_quote + 1, close_quote - open_quote - 1);
}

} // namespace

std::string vendor_vulkan_driver() {
    // 1. What the device itself declares.
    for (const std::string& name : list_dir("/vendor/etc/vulkan/icd.d", nullptr, ".json")) {
        std::string json;
        if (!read_file("/vendor/etc/vulkan/icd.d/" + name, &json)) continue;
        const std::string path = icd_library_path(json);
        if (!path.empty() && readable(path)) return path;
    }
    // 2. The usual location, when the manifest is unreadable but the driver is not.
    for (const char* dir : {"/vendor/lib64/hw", "/vendor/lib/hw", "/odm/lib64/hw"}) {
        std::vector<std::string> names = list_dir(dir, "vulkan", ".so");
        if (names.empty()) continue;
        // Mali first: this is the Dimensity/A-series case.
        for (const std::string& name : names) {
            if (name.find("mali") != std::string::npos) {
                const std::string path = std::string(dir) + "/" + name;
                if (readable(path)) return path;
            }
        }
        for (const std::string& name : names) {
            const std::string path = std::string(dir) + "/" + name;
            if (readable(path)) return path;
        }
    }
    return std::string();
}

std::vector<std::string> elf_needed(const std::string& path) {
    std::vector<std::string> needed;
    std::string bytes;
    if (!read_file(path, &bytes)) return needed;
    if (bytes.size() < sizeof(Elf64_Ehdr)) return needed;
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(bytes.data());
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64) return needed;
    if (eh->e_phoff == 0 || eh->e_phentsize != sizeof(Elf64_Phdr)) return needed;
    if (eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > bytes.size()) return needed;

    const Elf64_Phdr* dynamic = nullptr;
    for (int i = 0; i < eh->e_phnum; ++i) {
        const auto* ph = reinterpret_cast<const Elf64_Phdr*>(bytes.data() + eh->e_phoff + (uint64_t)i * sizeof(Elf64_Phdr));
        if (ph->p_type == PT_DYNAMIC) {
            dynamic = ph;
            break;
        }
    }
    if (!dynamic || dynamic->p_offset + dynamic->p_filesz > bytes.size()) return needed;

    // DT_STRTAB is a virtual address; map it back to a file offset through the
    // load segment that contains it.
    const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(bytes.data() + dynamic->p_offset);
    const size_t dyn_count = dynamic->p_filesz / sizeof(Elf64_Dyn);
    Elf64_Addr strtab_addr = 0;
    std::vector<Elf64_Xword> offsets;
    for (size_t i = 0; i < dyn_count; ++i) {
        if (dyn[i].d_tag == DT_NULL) break;
        if (dyn[i].d_tag == DT_STRTAB) strtab_addr = dyn[i].d_un.d_ptr;
        if (dyn[i].d_tag == DT_NEEDED) offsets.push_back(dyn[i].d_un.d_val);
    }
    if (strtab_addr == 0) return needed;
    size_t strtab_off = 0;
    bool mapped = false;
    for (int i = 0; i < eh->e_phnum; ++i) {
        const auto* ph = reinterpret_cast<const Elf64_Phdr*>(bytes.data() + eh->e_phoff + (uint64_t)i * sizeof(Elf64_Phdr));
        if (ph->p_type != PT_LOAD) continue;
        if (strtab_addr >= ph->p_vaddr && strtab_addr < ph->p_vaddr + ph->p_filesz) {
            strtab_off = (size_t)(ph->p_offset + (strtab_addr - ph->p_vaddr));
            mapped = true;
            break;
        }
    }
    if (!mapped) return needed;
    for (Elf64_Xword off : offsets) {
        const size_t at = strtab_off + (size_t)off;
        if (at >= bytes.size()) continue;
        const char* name = bytes.c_str() + at;
        const size_t len = strnlen(name, bytes.size() - at);
        if (len > 0 && len < 256) needed.emplace_back(name, len);
    }
    return needed;
}

VulkanStage stage_vendor_vulkan(const std::string& dst_dir, const std::vector<std::string>& search_dirs) {
    VulkanStage result;
    mkdir(dst_dir.c_str(), 0755);

    std::string driver = vendor_vulkan_driver();
    bool from_vendor = true;
    if (driver.empty() || !readable(driver)) {
        // The app cannot open /vendor: take what the shell staged instead.
        from_vendor = false;
        for (const std::string& name : list_dir(kShellStagedVulkanDir, "vulkan", ".so")) {
            const std::string path = std::string(kShellStagedVulkanDir) + "/" + name;
            if (driver.empty() || (name.find("mali") != std::string::npos &&
                                   driver.find("mali") == std::string::npos)) {
                driver = path;
            }
        }
    }
    if (driver.empty()) {
        result.error = "no Vulkan driver: /vendor/etc/vulkan/icd.d is unreadable and nothing is staged";
        return result;
    }
    result.source = driver;

    // Re-stage when the vendor driver changed, otherwise leave the copy alone.
    struct stat st {};
    const std::string stamp_path = dst_dir + "/.stamp";
    std::string stamp;
    if (stat(driver.c_str(), &st) == 0) {
        char want[160];
        // v2: the first staging rule copied platform libraries too, so a
        // directory stamped by it has to be redone rather than reused.
        snprintf(want, sizeof(want), "v2:%lld:%lld", (long long)st.st_size, (long long)st.st_mtime);
        if (read_file(stamp_path, &stamp) && stamp == want) {
            const std::string name = driver.substr(driver.rfind('/') + 1);
            const std::string copy = dst_dir + "/" + name;
            if (exists(copy)) {
                result.driver = copy;
                for (const std::string& n : list_dir(dst_dir, nullptr, ".so")) {
                    result.names.push_back(n);
                    result.files++;
                }
                return result;
            }
        }
    }

    // Copy the driver and everything it declares, resolving each name in the
    // places a vendor library may live.
    std::vector<std::string> pending{driver};
    // Where a vendor library may live. /system/lib64 is deliberately absent:
    // those are the platform's own libraries, already on the default search path
    // of every process we spawn, and staging a copy of one shadows the real
    // thing - the platform's liblog then binds to the app's libc++_shared.so and
    // dies on a symbol only the platform libc++ has (__hash_memory).
    std::vector<std::string> dirs{"/vendor/lib64", "/vendor/lib64/hw", "/vendor/lib64/egl",
                                  "/odm/lib64",    "/odm/lib64/hw",    "/odm/lib64/egl"};
    for (const std::string& extra : search_dirs) {
        if (!extra.empty()) dirs.push_back(extra);
    }
    if (!from_vendor) dirs.insert(dirs.begin(), kShellStagedVulkanDir);

    // Anything the platform provides, or that already sits on the default search
    // path of every process we spawn (the app's own lib dir), is left alone: the
    // loader finds it without a copy, and a copy is what shadows the real thing.
    auto provided = [&search_dirs](const std::string& dep) {
        for (const char* dir : {"/system/lib64", "/system/lib64/hw", "/system/lib64/vndk-sp"}) {
            if (exists(std::string(dir) + "/" + dep)) return true;
        }
        for (const std::string& dir : search_dirs) {
            if (!dir.empty() && exists(dir + "/" + dep)) return true;
        }
        return false;
    };

    std::vector<std::string> seen;
    int copied = 0;
    while (!pending.empty()) {
        const std::string src = pending.back();
        pending.pop_back();
        const std::string name = src.substr(src.rfind('/') + 1);
        if (name.empty() || std::find(seen.begin(), seen.end(), name) != seen.end()) continue;
        seen.push_back(name);
        if (!copy_file(src, dst_dir + "/" + name)) {
            if (result.error.empty()) result.error = "cannot copy " + src + ": " + strerror(errno);
            continue;
        }
        ++copied;
        result.names.push_back(name);
        for (const std::string& dep : elf_needed(src)) {
            if (std::find(seen.begin(), seen.end(), dep) != seen.end()) continue;
            if (exists(dst_dir + "/" + dep)) {
                seen.push_back(dep);
                continue;
            }
            // The platform provides it, or it already sits on the default search
            // path of every process we spawn (the app's own lib dir): either way
            // the loader finds it without a copy, and a copy is what shadows.
            if (provided(dep)) {
                seen.push_back(dep);
                continue;
            }
            for (const std::string& dir : dirs) {
                const std::string candidate = dir + "/" + dep;
                if (readable(candidate)) {
                    pending.push_back(candidate);
                    break;
                }
            }
            // A dependency nothing provides is the loader's business: it either
            // comes from the app namespace or the probe below reports it.
        }
    }
    result.files = copied;
    result.driver = dst_dir + "/" + driver.substr(driver.rfind('/') + 1);
    if (copied > 0 && stat(driver.c_str(), &st) == 0) {
        char want[160];
        snprintf(want, sizeof(want), "v2:%lld:%lld", (long long)st.st_size, (long long)st.st_mtime);
        if (FILE* f = fopen(stamp_path.c_str(), "w")) {
            fputs(want, f);
            fclose(f);
        }
    }
    if (copied == 0 && result.error.empty()) result.error = "nothing copied from " + driver;
    return result;
}

} // namespace vine::rootless
