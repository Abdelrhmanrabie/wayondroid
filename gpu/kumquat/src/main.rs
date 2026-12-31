//! The rootless engine's GPU server: guest gfxstream-vk connects to it
//! over kumquat's socket, and it renders through the host's Vulkan.
//!
//! Usage: vine_kumquat GPU_SOCKET GRALLOC_SOCKET [AHB_SOCKET]
//!
//! The guest's gralloc allocates its buffers on GRALLOC_SOCKET (see the
//! wayondroid patch to the kumquat server). AHB_SOCKET, an abstract
//! SOCK_SEQPACKET name, hands the app a resource's AHardwareBuffer so it
//! can show guest frames without copying them: the app sends a u32
//! resource id, gets a u32 status (0: ok) and then the buffer, in
//! AHardwareBuffer_sendHandleToUnixSocket's format.

use std::ffi::CStr;
use std::os::raw::c_int;

use kumquat_virtio::kumquat::KumquatBuilder;

#[repr(C)]
struct NativeHandle {
    version: c_int,
    num_fds: c_int,
    num_ints: c_int,
    data: [c_int; 0],
}

type GetNativeHandle = unsafe extern "C" fn(*const libc::c_void) -> *const NativeHandle;
type SendHandle = unsafe extern "C" fn(*const libc::c_void, c_int) -> c_int;
type Release = unsafe extern "C" fn(*mut libc::c_void);

extern "C" {
    // libgfxstream_backend (gfxstream patch 02): the AHB this color buffer
    // already lives in, when the renderer keeps it in memory both sides see -
    // the Vulkan path. Null on the GLES renderer, whose pixels are in a host
    // GL texture. The AHB comes with a reference the caller releases.
    fn tawc_gfxstream_lookup_ahb(handle: u32) -> *mut libc::c_void;
    // The same buffer read back into an AHB kept for that resource, for the
    // renderer that cannot hand its own out.
    fn tawc_gfxstream_frame_ahb(
        handle: u32,
        width: u32,
        height: u32,
        fresh: *mut u32,
    ) -> *mut libc::c_void;
}

fn nativewindow(name: &CStr) -> *mut libc::c_void {
    static LIB: std::sync::OnceLock<usize> = std::sync::OnceLock::new();
    let lib = *LIB.get_or_init(|| unsafe {
        let lib = libc::dlopen(c"libnativewindow.so".as_ptr(), libc::RTLD_NOW);
        if lib.is_null() {
            eprintln!("vine_kumquat: dlopen libnativewindow.so: {}", CStr::from_ptr(libc::dlerror()).to_string_lossy());
        }
        lib as usize
    });
    if lib == 0 {
        return std::ptr::null_mut();
    }
    unsafe { libc::dlsym(lib as *mut libc::c_void, name.as_ptr()) }
}

fn get_native_handle() -> Option<GetNativeHandle> {
    let sym = nativewindow(c"AHardwareBuffer_getNativeHandle");
    (!sym.is_null()).then(|| unsafe { std::mem::transmute::<*mut libc::c_void, GetNativeHandle>(sym) })
}

/// Host-visible memory is an AHB; the guest maps its gralloc dmabuf.
fn ahb_export(ahb: i64) -> Result<i32, ()> {
    let get = get_native_handle().ok_or(())?;
    let nh = unsafe { get(ahb as *const libc::c_void) };
    if nh.is_null() || unsafe { (*nh).num_fds } < 1 {
        return Err(());
    }
    let fd = unsafe { *(*nh).data.as_ptr() };
    let dup = unsafe { libc::dup(fd) };
    if dup < 0 { Err(()) } else { Ok(dup) }
}

/// Answers one app connection on the AHB socket until it closes
fn serve_ahb(fd: c_int, send: SendHandle, release: Release) {
    // Which path the frames actually take, counted rather than judged by how
    // the screen feels: zero-copy means the app was handed the renderer's own
    // buffer, readback means we copied the frame out for it.
    let mut served: u64 = 0;
    let mut zero_copy: u64 = 0;
    loop {
        // One request, four little-endian words: the color buffer's id, the
        // frame's size, and whether the caller already holds this resource's
        // AHB. Status 0 means "refilled in place, use the one you have", 2
        // means "here is the handle", 1 means "not a color buffer".
        let mut req = [0u8; 16];
        let n = unsafe { libc::recv(fd, req.as_mut_ptr().cast(), 16, 0) };
        if n != 16 {
            break;
        }
        let word = |i: usize| u32::from_le_bytes([req[i], req[i + 1], req[i + 2], req[i + 3]]);
        let have = word(12);
        let handle = word(0);
        // Zero-copy first. When the renderer keeps this color buffer in an AHB
        // the host can see - the Vulkan path - that AHB is the frame, it does
        // not change, and the app receives its handle once and keeps showing
        // it. The GLES renderer answers null here, and only then is the frame
        // copied out into an AHB of our own.
        let direct = unsafe { tawc_gfxstream_lookup_ahb(handle) };
        let mut fresh: u32 = 0;
        let ahb = if direct.is_null() {
            unsafe { tawc_gfxstream_frame_ahb(handle, word(4), word(8), &mut fresh) }
        } else {
            direct
        };
        let status: u32 = if ahb.is_null() {
            1
        } else if have == 0 || fresh != 0 {
            2
        } else {
            0
        };
        if status != 1 {
            served += 1;
            if !direct.is_null() {
                zero_copy += 1;
            }
            if served % 300 == 0 {
                eprintln!(
                    "vine_kumquat: frames {}: zero-copy {}, readback {}",
                    served,
                    zero_copy,
                    served - zero_copy
                );
            }
        }
        let sent = unsafe { libc::send(fd, status.to_le_bytes().as_ptr().cast(), 4, libc::MSG_NOSIGNAL) } == 4
            && (status != 2 || unsafe { send(ahb, fd) } == 0);
        if !ahb.is_null() {
            unsafe { release(ahb) };
        }
        if !sent {
            break;
        }
    }
    unsafe { libc::close(fd) };
}

fn listen_ahb(name: &str) {
    let send = nativewindow(c"AHardwareBuffer_sendHandleToUnixSocket");
    let release = nativewindow(c"AHardwareBuffer_release");
    if send.is_null() || release.is_null() {
        eprintln!("vine_kumquat: no AHardwareBuffer socket API, frames go through the CPU");
        return;
    }
    let send = unsafe { std::mem::transmute::<*mut libc::c_void, SendHandle>(send) };
    let release = unsafe { std::mem::transmute::<*mut libc::c_void, Release>(release) };
    let fd = unsafe { libc::socket(libc::AF_UNIX, libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC, 0) };
    let mut sa: libc::sockaddr_un = unsafe { std::mem::zeroed() };
    sa.sun_family = libc::AF_UNIX as libc::sa_family_t;
    let bytes = name.as_bytes();
    if fd < 0 || bytes.len() + 1 > sa.sun_path.len() {
        eprintln!("vine_kumquat: cannot make the AHB socket");
        return;
    }
    // Abstract: a leading NUL, no terminator
    for (i, b) in bytes.iter().enumerate() {
        sa.sun_path[i + 1] = *b as libc::c_char;
    }
    let len = (std::mem::size_of::<libc::sa_family_t>() + 1 + bytes.len()) as libc::socklen_t;
    if unsafe { libc::bind(fd, (&sa as *const libc::sockaddr_un).cast(), len) } != 0
        || unsafe { libc::listen(fd, 4) } != 0
    {
        eprintln!("vine_kumquat: AHB socket {}: {}", name, std::io::Error::last_os_error());
        unsafe { libc::close(fd) };
        return;
    }
    std::thread::spawn(move || loop {
        let c = unsafe { libc::accept4(fd, std::ptr::null_mut(), std::ptr::null_mut(), libc::SOCK_CLOEXEC) };
        if c >= 0 {
            std::thread::spawn(move || serve_ahb(c, send, release));
        } else if std::io::Error::last_os_error().raw_os_error() != Some(libc::EINTR) {
            eprintln!("vine_kumquat: AHB socket accept: {}", std::io::Error::last_os_error());
            return;
        }
    });
}

/// kumquat and rutabaga log through `log`; send it to our log file
struct StderrLog;

impl log::Log for StderrLog {
    fn enabled(&self, m: &log::Metadata) -> bool {
        m.level() <= log::max_level()
    }
    fn log(&self, r: &log::Record) {
        if self.enabled(r.metadata()) {
            eprintln!("vine_kumquat: {} {}", r.level(), r.args());
        }
    }
    fn flush(&self) {}
}

static LOGGER: StderrLog = StderrLog;

fn main() {
    // kumquat and rutabaga say what they are doing at info: the guest connecting,
    // the capset it asks for, instance and device creation. With that silenced a
    // guest that never reached the GPU looks exactly like one that reached it and
    // stalled, which is the question we are trying to answer.
    let level = match std::env::var("VINE_KUMQUAT_LOG").unwrap_or_else(|_| "info".into()).as_str() {
        "trace" => log::LevelFilter::Trace,
        "debug" => log::LevelFilter::Debug,
        "warn" => log::LevelFilter::Warn,
        "off" => log::LevelFilter::Off,
        _ => log::LevelFilter::Info,
    };
    let _ = log::set_logger(&LOGGER).map(|_| log::set_max_level(level));
    let args: Vec<String> = std::env::args().collect();
    if args.len() != 3 && args.len() != 4 {
        eprintln!("usage: vine_kumquat GPU_SOCKET GRALLOC_SOCKET [AHB_SOCKET]");
        std::process::exit(2);
    }
    // gfxstream's renderer library configures itself for swiftshader_indirect
    // unless ANDROID_EMU_RENDERER says otherwise, and this build ships no
    // SwiftShader: the renderer then never initialises, and the frame-buffer
    // wait inside stream_renderer_init never returns. "host" is the phone's own
    // Vulkan - the driver the probe brings up in under a second.
    if std::env::var_os("ANDROID_EMU_RENDERER").is_none() {
        std::env::set_var("ANDROID_EMU_RENDERER", "host");
        eprintln!("vine_kumquat: ANDROID_EMU_RENDERER was unset, using host");
    }
    // Which capset the guest negotiates decides which renderer the host builds.
    // "gfxstream-gles" is the one that runs the guest's GLES on the host's own
    // EGL/GLES (gfxstream calls it EglOnEgl); "gfxstream-vulkan" goes through
    // the host's Vulkan and its compositor. The GLES path is mature on every
    // driver, so it is the default; VINE_GPU_CAPS brings the other one back.
    // Vulkan first now: it is the only renderer whose color buffers are AHBs
    // the app can show without a copy, and the crash that made us move to GLES
    // (Android's global Vulkan commands, gfxstream patch 04) is fixed in this
    // build. Both are served, so the guest still has GLES to fall back on.
    let capset = std::env::var("VINE_GPU_CAPS").unwrap_or_else(|_| "gfxstream-vulkan:gfxstream-gles".into());
    // gfxstream's host only takes the EGL path when this is set, even with the
    // GLES decoder compiled in.
    if std::env::var_os("ANDROID_EGL_ON_EGL").is_none() {
        std::env::set_var("ANDROID_EGL_ON_EGL", "1");
    }
    eprintln!(
        "vine_kumquat: capset {} (VINE_GPU_CAPS), ANDROID_EGL_ON_EGL={}",
        capset,
        std::env::var("ANDROID_EGL_ON_EGL").unwrap_or_default()
    );
    let socket = args[1].clone();
    let _ = kumquat_virtio::rutabaga_gfx::set_ahb_export_callback(ahb_export);
    let _ = std::fs::remove_file(&socket);
    let mut kumquat = match KumquatBuilder::new()
        .set_capset_names(capset.clone())
        // Needs /dev/udmabuf, which apps may not open; FATAL when it fails
        .set_renderer_features("VulkanAllocateHostVisibleAsUdmabuf:disabled".into())
        .set_gpu_socket(Some(socket.clone()))
        .set_gralloc_socket(Some(args[2].clone()))
        .build()
    {
        Ok(k) => k,
        Err(e) => {
            eprintln!("vine_kumquat: {:?}", e);
            std::process::exit(1);
        }
    };
    if let Some(name) = args.get(3).filter(|n| !n.is_empty()) {
        listen_ahb(name);
    }
    eprintln!(
        "vine_kumquat: listening on {} (gralloc {}, ahb {})",
        socket,
        args[2],
        args.get(3).map(|s| s.as_str()).unwrap_or("-")
    );
    loop {
        if let Err(e) = kumquat.run() {
            eprintln!("vine_kumquat: {:?}", e);
            std::process::exit(1);
        }
    }
}
