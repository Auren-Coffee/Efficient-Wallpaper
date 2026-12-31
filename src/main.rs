//! vwall <video.mp4> - looping H.264 MP4 wallpaper for Wayland.
//!
//! Specialized for one format: 8-bit H.264 in MP4, up to 10 seconds, looped.
//! VA-API (AMD VCN) decodes into GPU memory, the frame is exported as an NV12
//! DMA-BUF and handed to the compositor. Pixels are never copied or touched by the CPU.

use ffmpeg_sys_next as ff;
use std::ffi::{CStr, CString};
use std::io::{BufRead, BufReader};
use std::os::fd::{AsFd, AsRawFd, BorrowedFd};
use std::os::unix::ffi::OsStrExt;
use std::ptr::{null, null_mut};
use std::time::{Duration, Instant};
use wayland_client::globals::{registry_queue_init, GlobalListContents};
use wayland_client::protocol::{wl_buffer, wl_callback, wl_compositor, wl_region, wl_registry, wl_surface};
use wayland_client::{delegate_noop, Connection, Dispatch, EventQueue, QueueHandle};
use wayland_protocols::wp::linux_dmabuf::zv1::client::{
    zwp_linux_buffer_params_v1::{self as params, ZwpLinuxBufferParamsV1},
    zwp_linux_dmabuf_v1::{self as dmabuf, ZwpLinuxDmabufV1},
};
use wayland_protocols::wp::viewporter::client::{wp_viewport::WpViewport, wp_viewporter::WpViewporter};
use wayland_protocols_wlr::layer_shell::v1::client::{
    zwlr_layer_shell_v1::{Layer, ZwlrLayerShellV1},
    zwlr_layer_surface_v1::{self as layer, Anchor, KeyboardInteractivity, ZwlrLayerSurfaceV1},
};

const MAX_FPS: f64 = 30.0;
// 10 seconds with 100 ms slack for container/frame-duration rounding.
const MAX_DURATION_US: i64 = 10_100_000;
const DRM_FORMAT_MOD_INVALID: u64 = 0x00ff_ffff_ffff_ffff;

type Result<T> = std::result::Result<T, String>;

fn has_mp4_extension(path: &std::ffi::OsStr) -> bool {
    std::path::Path::new(path)
        .extension()
        .is_some_and(|ext| ext.as_bytes().eq_ignore_ascii_case(b"mp4"))
}

fn validate_duration_us(duration_us: i64) -> Result<()> {
    if duration_us <= 0 {
        return Err("video duration is missing; a bounded MP4 duration is required".into());
    }
    if duration_us > MAX_DURATION_US {
        return Err(format!(
            "video is {:.1}s long (maximum supported is 10s)",
            duration_us as f64 / 1_000_000.0
        ));
    }
    Ok(())
}

// ---------------------------------------------------------------- FFmpeg ----

#[link(name = "va")]
extern "C" {
    fn vaSyncSurface(display: *mut libc::c_void, surface: u32) -> libc::c_int;
}

// Mirrors libavutil/hwcontext_drm.h (stable public ABI).
#[repr(C)]
#[derive(Clone, Copy)]
struct DrmObject { fd: libc::c_int, size: usize, modifier: u64 }
#[repr(C)]
#[derive(Clone, Copy)]
struct DrmPlane { object: libc::c_int, offset: isize, pitch: isize }
#[repr(C)]
struct DrmLayer { format: u32, nb_planes: libc::c_int, planes: [DrmPlane; 4] }
#[repr(C)]
struct DrmDesc { nb_objects: libc::c_int, objects: [DrmObject; 4], nb_layers: libc::c_int, layers: [DrmLayer; 4] }

const fn fourcc(s: &[u8; 4]) -> u32 {
    u32::from_le_bytes(*s)
}

/// Owned AVFrame reference. Holding it keeps the decoder from reusing the surface.
struct Frame(*mut ff::AVFrame);

impl Frame {
    fn new() -> Result<Self> {
        let f = unsafe { ff::av_frame_alloc() };
        if f.is_null() {
            Err("out of memory allocating video frame".into())
        } else {
            Ok(Frame(f))
        }
    }
    fn surface(&self) -> u32 {
        unsafe { (*self.0).data[3] as usize as u32 }
    }
}

impl Drop for Frame {
    fn drop(&mut self) {
        unsafe { ff::av_frame_free(&mut self.0) }
    }
}

/// Pins a hardware-frame pool while its identity is used for cache lookup.
struct BufferRef(*mut ff::AVBufferRef);

impl Drop for BufferRef {
    fn drop(&mut self) {
        unsafe { ff::av_buffer_unref(&mut self.0) };
    }
}

fn check(code: i32, what: &str) -> Result<i32> {
    if code >= 0 {
        return Ok(code);
    }
    let mut buf = [0 as libc::c_char; 128];
    unsafe { ff::av_strerror(code, buf.as_mut_ptr(), buf.len()) };
    let msg = unsafe { CStr::from_ptr(buf.as_ptr()) }.to_string_lossy();
    Err(format!("{what}: {msg}"))
}

/// First render node owned by AMD (PCI vendor 0x1002), so a dGPU is never woken.
fn amd_render_node() -> Result<CString> {
    for n in 128..192 {
        let vendor = std::fs::read_to_string(format!("/sys/class/drm/renderD{n}/device/vendor"));
        if vendor.is_ok_and(|v| v.trim() == "0x1002") {
            return Ok(CString::new(format!("/dev/dri/renderD{n}")).unwrap());
        }
    }
    Err("no AMD GPU render node found".into())
}

unsafe extern "C" fn pick_vaapi(
    _: *mut ff::AVCodecContext,
    mut list: *const ff::AVPixelFormat,
) -> ff::AVPixelFormat {
    while *list != ff::AVPixelFormat::AV_PIX_FMT_NONE {
        if *list == ff::AVPixelFormat::AV_PIX_FMT_VAAPI {
            return *list;
        }
        list = list.add(1);
    }
    // No software fallback: it would blow the CPU budget.
    ff::AVPixelFormat::AV_PIX_FMT_NONE
}

// Raw FFmpeg handles are owned here to keep the C API boundary explicit.
struct Decoder {
    fmt: *mut ff::AVFormatContext,
    ctx: *mut ff::AVCodecContext,
    pkt: *mut ff::AVPacket,
    scratch: *mut ff::AVFrame,
    va_display: *mut libc::c_void,
    stream: i32,
    width: i32,
    height: i32,
    fps: f64,
}

impl Decoder {
    unsafe fn open(path: &std::ffi::OsStr) -> Result<Self> {
        ff::av_log_set_level(ff::AV_LOG_ERROR);

        // "file:" stops FFmpeg from treating the argument as a URL.
        let url = CString::new([b"file:", path.as_bytes()].concat()).map_err(|_| "bad path")?;
        let mp4 = ff::av_find_input_format(c"mp4".as_ptr());
        if mp4.is_null() {
            return Err("FFmpeg MP4 demuxer is unavailable".into());
        }
        let mut fmt = null_mut();
        check(ff::avformat_open_input(&mut fmt, url.as_ptr(), mp4, null_mut()), "open mp4")?;

        // No avformat_find_stream_info: the MP4 header already gives codec, size,
        // duration, frame rate and B-frame delay, and probing may decode in software.

        let stream = check(
            ff::av_find_best_stream(fmt, ff::AVMediaType::AVMEDIA_TYPE_VIDEO, -1, -1, null_mut(), 0),
            "find video stream",
        )?;

        // Do not even demux audio or other tracks.
        for i in 0..(*fmt).nb_streams as i32 {
            if i != stream {
                (**(*fmt).streams.add(i as usize)).discard = ff::AVDiscard::AVDISCARD_ALL;
            }
        }

        let st = *(*fmt).streams.add(stream as usize);
        let par = (*st).codecpar;
        if (*par).width <= 0 || (*par).height <= 0 {
            return Err("invalid video dimensions".into());
        }

        let dur_us = if (*st).duration > 0 && (*st).time_base.num > 0 && (*st).time_base.den > 0 {
            ff::av_rescale_q(
                (*st).duration,
                (*st).time_base,
                ff::AVRational { num: 1, den: 1_000_000 },
            )
        } else if (*fmt).duration > 0 {
            (*fmt).duration
        } else {
            0
        };
        validate_duration_us(dur_us)?;

        if (*par).codec_id != ff::AVCodecID::AV_CODEC_ID_H264 {
            return Err("only 8-bit H.264 video in MP4 is supported".into());
        }
        let codec = ff::avcodec_find_decoder(ff::AVCodecID::AV_CODEC_ID_H264);
        if codec.is_null() {
            return Err("FFmpeg has no H.264 decoder".into());
        }
        let ctx = ff::avcodec_alloc_context3(codec);
        if ctx.is_null() {
            return Err("out of memory".into());
        }
        check(ff::avcodec_parameters_to_context(ctx, par), "codec parameters")?;

        let node = amd_render_node()?;
        let mut device = null_mut();
        check(
            ff::av_hwdevice_ctx_create(
                &mut device,
                ff::AVHWDeviceType::AV_HWDEVICE_TYPE_VAAPI,
                node.as_ptr(),
                null_mut(),
                0,
            ),
            "open VA-API (is mesa-va-drivers installed?)",
        )?;
        // AVVAAPIDeviceContext starts with the VADisplay.
        let hw = (*((*device).data as *mut ff::AVHWDeviceContext)).hwctx;
        let va_display = *(hw as *const *mut libc::c_void);

        (*ctx).hw_device_ctx = device; // ownership moves to the codec context
        (*ctx).get_format = Some(pick_vaapi);
        (*ctx).thread_count = 1; // the GPU decodes; CPU threads only cost RAM
        check(ff::avcodec_open2(ctx, codec, null_mut()), "open decoder")?;

        let rate = (*st).avg_frame_rate;
        let fps = if rate.num > 0 && rate.den > 0 { rate.num as f64 / rate.den as f64 } else { MAX_FPS };
        let mut pkt = ff::av_packet_alloc();
        if pkt.is_null() {
            return Err("out of memory allocating video packet".into());
        }
        let scratch = ff::av_frame_alloc();
        if scratch.is_null() {
            ff::av_packet_free(&mut pkt);
            return Err("out of memory allocating decoder frame".into());
        }
        Ok(Decoder { fmt, ctx, pkt, scratch, va_display, stream, width: (*par).width, height: (*par).height, fps })
    }

    /// Release FFmpeg-owned allocations when playback exits.
    fn drop_resources(&mut self) {
        unsafe {
            if !self.scratch.is_null() {
                ff::av_frame_free(&mut self.scratch);
            }
            if !self.pkt.is_null() {
                ff::av_packet_free(&mut self.pkt);
            }
            if !self.ctx.is_null() {
                ff::avcodec_free_context(&mut self.ctx);
            }
            if !self.fmt.is_null() {
                ff::avformat_close_input(&mut self.fmt);
            }
        }
    }

    /// Decode one source frame. Cloning is only needed for frames being displayed;
    /// discarded frames reuse the same scratch AVFrame and allocate nothing.
    unsafe fn next(&mut self, retain: bool) -> Result<Option<Frame>> {
        ff::av_frame_unref(self.scratch);
        let mut rewinds = 0;
        loop {
            let r = ff::avcodec_receive_frame(self.ctx, self.scratch);
            if r >= 0 {
                if (*self.scratch).format != ff::AVPixelFormat::AV_PIX_FMT_VAAPI as i32 {
                    ff::av_frame_unref(self.scratch);
                    return Err("GPU cannot decode this H.264 profile".into());
                }
                let output = if retain {
                    let cloned = ff::av_frame_clone(self.scratch);
                    if cloned.is_null() {
                        ff::av_frame_unref(self.scratch);
                        return Err("out of memory retaining video frame".into());
                    }
                    Some(Frame(cloned))
                } else {
                    None
                };
                ff::av_frame_unref(self.scratch);
                return Ok(output);
            }
            if r == ff::AVERROR_EOF {
                // Decoder fully drained: loop back to the start.
                rewinds += 1;
                if rewinds > 1 {
                    return Err("video produced no frames".into());
                }
                ff::avcodec_flush_buffers(self.ctx);
                check(ff::av_seek_frame(self.fmt, self.stream, 0, ff::AVSEEK_FLAG_BACKWARD), "rewind")?;
                continue;
            }
            if r != ff::AVERROR(libc::EAGAIN) {
                check(r, "decode (unsupported H.264 profile?)")?;
            }
            let r = ff::av_read_frame(self.fmt, self.pkt);
            if r == ff::AVERROR_EOF {
                check(ff::avcodec_send_packet(self.ctx, null()), "drain")?;
                continue;
            }
            check(r, "read")?;
            if (*self.pkt).stream_index == self.stream {
                let r = ff::avcodec_send_packet(self.ctx, self.pkt);
                ff::av_packet_unref(self.pkt);
                check(r, "decode (unsupported H.264 profile?)")?;
            } else {
                ff::av_packet_unref(self.pkt);
            }
        }
    }
}

impl Drop for Decoder {
    fn drop(&mut self) {
        self.drop_resources();
    }
}

// --------------------------------------------------------------- Wayland ----

struct Cached {
    pool: *mut u8,
    surface: u32,
    id: u64,
    buffer: wl_buffer::WlBuffer,
    held: Option<Frame>,
    retired: bool,
}

#[derive(Default)]
struct State {
    video: (i32, i32),
    viewport: Option<WpViewport>,
    compositor: Option<wl_compositor::WlCompositor>,
    formats: Vec<(u32, u64)>,
    cache: Vec<Cached>,
    configured: bool,
    waiting_frame: bool,
    closed: bool,
}

impl Dispatch<wl_registry::WlRegistry, GlobalListContents> for State {
    fn event(_: &mut Self, _: &wl_registry::WlRegistry, _: wl_registry::Event, _: &GlobalListContents, _: &Connection, _: &QueueHandle<Self>) {}
}

delegate_noop!(State: wl_compositor::WlCompositor);
delegate_noop!(State: wl_region::WlRegion);
delegate_noop!(State: ignore wl_surface::WlSurface);
delegate_noop!(State: WpViewporter);
delegate_noop!(State: WpViewport);
delegate_noop!(State: ZwlrLayerShellV1);
delegate_noop!(State: ignore ZwpLinuxBufferParamsV1);

impl Dispatch<ZwpLinuxDmabufV1, ()> for State {
    fn event(s: &mut Self, _: &ZwpLinuxDmabufV1, e: dmabuf::Event, _: &(), _: &Connection, _: &QueueHandle<Self>) {
        if let dmabuf::Event::Modifier { format, modifier_hi, modifier_lo } = e {
            // Only track NV12 modifiers to keep state tiny.
            if format == fourcc(b"NV12") {
                let modifier = (modifier_hi as u64) << 32 | modifier_lo as u64;
                if !s.formats.contains(&(format, modifier)) {
                    s.formats.push((format, modifier));
                }
            }
        }
    }
}

impl Dispatch<wl_buffer::WlBuffer, u64> for State {
    fn event(s: &mut Self, _: &wl_buffer::WlBuffer, e: wl_buffer::Event, id: &u64, _: &Connection, _: &QueueHandle<Self>) {
        if let wl_buffer::Event::Release = e {
            if let Some(i) = s.cache.iter().position(|c| c.id == *id) {
                s.cache[i].held = None; // surface goes back to the decoder pool
                if s.cache[i].retired {
                    let c = s.cache.swap_remove(i);
                    c.buffer.destroy();
                }
            }
        }
    }
}

impl Dispatch<wl_callback::WlCallback, ()> for State {
    fn event(s: &mut Self, _: &wl_callback::WlCallback, e: wl_callback::Event, _: &(), _: &Connection, _: &QueueHandle<Self>) {
        if let wl_callback::Event::Done { .. } = e {
            s.waiting_frame = false;
        }
    }
}

impl Dispatch<ZwlrLayerSurfaceV1, wl_surface::WlSurface> for State {
    fn event(s: &mut Self, ls: &ZwlrLayerSurfaceV1, e: layer::Event, surface: &wl_surface::WlSurface, _: &Connection, qh: &QueueHandle<Self>) {
        match e {
            layer::Event::Configure { serial, width, height } => {
                ls.ack_configure(serial);
                if width == 0 || height == 0 {
                    return;
                }
                let (w, h) = (width as i32, height as i32);
                let (vw, vh) = (s.video.0 as f64, s.video.1 as f64);
                // Fill the screen, cropping the overflow (like CSS "cover").
                let aspect = w as f64 / h as f64;
                let (cw, ch) = if vw / vh > aspect {
                    ((vh * aspect).min(vw), vh)
                } else {
                    (vw, (vw / aspect).min(vh))
                };
                let vp = s.viewport.as_ref().unwrap();
                vp.set_source(((vw - cw) / 2.0).max(0.0), ((vh - ch) / 2.0).max(0.0), cw, ch);
                vp.set_destination(w, h);
                // Opaque: the compositor can skip everything underneath.
                let region = s.compositor.as_ref().unwrap().create_region(qh, ());
                region.add(0, 0, w, h);
                surface.set_opaque_region(Some(&region));
                region.destroy();
                surface.commit();
                s.configured = true;
            }
            layer::Event::Closed => s.closed = true,
            _ => {}
        }
    }
}

/// Import a decoded NV12 surface as a wl_buffer. Happens once per surface in the pool.
unsafe fn import(
    frame: &Frame,
    linux_dmabuf: &ZwpLinuxDmabufV1,
    formats: &[(u32, u64)],
    qh: &QueueHandle<State>,
    id: u64,
) -> Result<wl_buffer::WlBuffer> {
    let drm = Frame::new()?;
    (*drm.0).format = ff::AVPixelFormat::AV_PIX_FMT_DRM_PRIME as i32;
    check(ff::av_hwframe_map(drm.0, frame.0, 1 /* AV_HWFRAME_MAP_READ */), "export DMA-BUF")?;
    let d = &*((*drm.0).data[0] as *const DrmDesc);

    if d.nb_layers <= 0 || d.nb_layers as usize > d.layers.len() {
        return Err("exported DMA-BUF has invalid layer count".into());
    }
    if d.nb_objects <= 0 || d.nb_objects as usize > d.objects.len() {
        return Err("exported DMA-BUF has invalid object count".into());
    }

    let format = fourcc(b"NV12");
    if d.layers[0].format != fourcc(b"R8  ") && d.layers[0].format != format {
        return Err(format!("only 8-bit NV12 H.264 is supported (got format {:#x})", d.layers[0].format));
    }

    let p = linux_dmabuf.create_params(qh, ());
    let mut index = 0;
    for l in &d.layers[..d.nb_layers as usize] {
        if l.nb_planes <= 0 || l.nb_planes as usize > l.planes.len() {
            p.destroy();
            return Err("exported DMA-BUF has invalid plane count".into());
        }
        for plane in &l.planes[..l.nb_planes as usize] {
            if plane.object < 0 || plane.object >= d.nb_objects {
                p.destroy();
                return Err("exported DMA-BUF has invalid plane object index".into());
            }
            let obj = d.objects[plane.object as usize];
            let send_mod = if formats.contains(&(format, obj.modifier)) {
                obj.modifier
            } else if formats.contains(&(format, DRM_FORMAT_MOD_INVALID)) {
                // linux-dmabuf-v1: DRM_FORMAT_MOD_INVALID tells the compositor
                // to derive the effective modifier implicitly from the DMA-BUF.
                DRM_FORMAT_MOD_INVALID
            } else {
                p.destroy();
                let offered: Vec<String> = formats
                    .iter()
                    .map(|f| format!("{:#x}", f.1))
                    .collect();
                return Err(format!(
                    "compositor does not accept NV12 with modifier {:#x} (it offers: [{}])",
                    obj.modifier,
                    offered.join(", ")
                ));
            };
            p.add(
                BorrowedFd::borrow_raw(obj.fd), // duplicated by wayland-client on send
                index,
                plane.offset as u32,
                plane.pitch as u32,
                (send_mod >> 32) as u32,
                send_mod as u32,
            );
            index += 1;
        }
    }
    let buffer = p.create_immed((*frame.0).width, (*frame.0).height, format, params::Flags::empty(), qh, id);
    p.destroy();
    Ok(buffer) // dropping `drm` closes our copies of the fds
}

/// Drop startup-only code (driver init, shader compiler) from RSS.
/// Only clean, read-only, private, file-backed pages are touched;
/// anything still needed is paged back in from the same file on next use.
fn release_startup_memory() {
    unsafe { libc::malloc_trim(0) };

    // Stream smaps through a small reusable buffer. Reading it all at once can
    // allocate several MiB and undo the RSS reduction this routine is meant to make.
    let Ok(file) = std::fs::File::open("/proc/self/smaps") else { return };
    let mut reader = BufReader::with_capacity(16 * 1024, file);
    let mut line = String::with_capacity(256);
    let (mut start, mut len, mut eligible) = (0usize, 0usize, false);

    loop {
        line.clear();
        match reader.read_line(&mut line) {
            Ok(0) | Err(_) => break,
            Ok(_) => {}
        }

        let mut fields = line.split_ascii_whitespace();
        let Some(key) = fields.next() else { continue };

        if let Some((a, b)) = key.split_once('-') {
            // Mapping header: range perms offset dev inode path
            let (Ok(a), Ok(b)) = (usize::from_str_radix(a, 16), usize::from_str_radix(b, 16)) else {
                eligible = false;
                continue;
            };
            let perms = fields.next().unwrap_or("").as_bytes();
            let _offset = fields.next();
            let _device = fields.next();
            let _inode = fields.next();
            let path = fields.next().unwrap_or("");
            start = a;
            len = b.saturating_sub(a);
            eligible = len != 0
                && perms.len() == 4
                && perms[1] == b'-'
                && perms[3] == b'p'
                && path.starts_with('/')
                && !path.starts_with("/dev/");
        } else if matches!(key, "Anonymous:" | "Private_Dirty:" | "Swap:") {
            // Modified or anonymous pages must never be discarded.
            eligible &= fields.next() == Some("0");
        } else if key == "VmFlags:" && eligible {
            unsafe { libc::madvise(start as *mut libc::c_void, len, libc::MADV_DONTNEED) };
        }
    }

    // Return the parser's small temporary buffers as well.
    drop(line);
    drop(reader);
    unsafe { libc::malloc_trim(0) };
}

/// Sleep until there is something to do. No busy loop; zero wakeups while hidden.
fn wait(queue: &mut EventQueue<State>, state: &mut State, due: Instant) -> Result<()> {
    let err = |e: &dyn std::fmt::Display| format!("wayland: {e}");
    loop {
        queue.dispatch_pending(state).map_err(|e| err(&e))?;
        if state.closed {
            return Ok(());
        }
        let ready = state.configured && !state.waiting_frame;
        let now = Instant::now();
        if ready && now >= due {
            return Ok(());
        }
        queue.flush().map_err(|e| err(&e))?;
        let Some(guard) = queue.prepare_read() else { continue };
        let timeout = if ready { (due - now).as_micros().div_ceil(1000) as i32 } else { -1 };
        let mut fd = libc::pollfd {
            fd: guard.connection_fd().as_fd().as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        if unsafe { libc::poll(&mut fd, 1, timeout) } > 0
            && (fd.revents & (libc::POLLIN | libc::POLLERR | libc::POLLHUP)) != 0
        {
            guard.read().map_err(|e| err(&e))?;
        }
    }
}

fn run() -> Result<()> {
    let mut args = std::env::args_os().skip(1);
    let (Some(path), None) = (args.next(), args.next()) else {
        return Err("usage: vwall <video.mp4>".into());
    };
    if !has_mp4_extension(&path) {
        return Err("only .mp4 video files are supported".into());
    }
    // One malloc arena, and return large freed blocks to the kernel.
    // Must run before the driver starts any threads.
    unsafe {
        libc::mallopt(libc::M_ARENA_MAX, 1);
        libc::mallopt(libc::M_MMAP_THRESHOLD, 128 * 1024);
        libc::mallopt(libc::M_TRIM_THRESHOLD, 256 * 1024);
    }

    // Ask Mesa for linear (untiled) video surfaces. Compositors often cannot
    // import AMD's tiled NV12. Must be set before VA-API is opened.
    match std::env::var("AMD_DEBUG") {
        Ok(v) if !v.is_empty() && !v.split(',').any(|t| t == "notiling") => {
            std::env::set_var("AMD_DEBUG", format!("{v},notiling"));
        }
        Err(_) => std::env::set_var("AMD_DEBUG", "notiling"),
        Ok(v) if v.is_empty() => std::env::set_var("AMD_DEBUG", "notiling"),
        _ => {}
    }

    let mut dec = unsafe { Decoder::open(&path)? };

    let conn = Connection::connect_to_env().map_err(|e| format!("no Wayland session: {e}"))?;
    let (globals, mut queue) = registry_queue_init::<State>(&conn).map_err(|e| e.to_string())?;
    let qh = queue.handle();
    let missing = |n: &str| format!("compositor lacks {n}");

    let compositor: wl_compositor::WlCompositor =
        globals.bind(&qh, 4..=4, ()).map_err(|_| missing("wl_compositor v4"))?;
    let shell: ZwlrLayerShellV1 = globals
        .bind(&qh, 1..=4, ())
        .map_err(|_| missing("wlr-layer-shell (GNOME is not supported)"))?;
    let linux_dmabuf: ZwpLinuxDmabufV1 =
        globals.bind(&qh, 3..=3, ()).map_err(|_| missing("linux-dmabuf v3"))?;
    let viewporter: WpViewporter = globals.bind(&qh, 1..=1, ()).map_err(|_| missing("viewporter"))?;

    let surface = compositor.create_surface(&qh, ());
    let ls = shell.get_layer_surface(&surface, None, Layer::Background, "vwall".into(), &qh, surface.clone());
    ls.set_anchor(Anchor::Top | Anchor::Bottom | Anchor::Left | Anchor::Right);
    ls.set_exclusive_zone(-1);
    ls.set_keyboard_interactivity(KeyboardInteractivity::None);
    let input = compositor.create_region(&qh, ()); // empty: clicks pass through
    surface.set_input_region(Some(&input));
    input.destroy();

    let mut state = State {
        video: (dec.width, dec.height),
        viewport: Some(viewporter.get_viewport(&surface, &qh, ())),
        compositor: Some(compositor),
        ..State::default()
    };
    surface.commit();
    queue.roundtrip(&mut state).map_err(|e| e.to_string())?;

    // Show at most MAX_FPS; faster sources drop frames evenly.
    let out_fps = dec.fps.min(MAX_FPS);
    let interval = Duration::from_secs_f64(1.0 / out_fps);
    let keep = out_fps / dec.fps;
    let mut credit = 1.0 - keep;
    let mut due = Instant::now();
    let mut pool: *mut u8 = null_mut();
    let mut pool_ref = BufferRef(null_mut());
    let mut next_id = 0u64;
    let mut shown = 0u32;

    loop {
        wait(&mut queue, &mut state, due)?;
        if state.closed {
            return Ok(());
        }

        let frame = loop {
            credit += keep;
            let retain = credit >= 1.0 - 1e-6;
            if retain {
                credit -= 1.0;
            }
            if let Some(frame) = unsafe { dec.next(retain)? } {
                break frame;
            }
        };

        // A new surface pool (rare: stream parameters changed) invalidates the cache.
        unsafe {
            let hw = (*frame.0).hw_frames_ctx;
            if hw.is_null() {
                return Err("decoded frame has no hardware frame context".into());
            }
            let frame_pool = (*hw).data;
            if frame_pool != pool {
                // Keep old frames alive until the compositor releases their buffers.
                let mut i = 0;
                while i < state.cache.len() {
                    if state.cache[i].held.is_some() {
                        state.cache[i].retired = true;
                        i += 1;
                    } else {
                        let c = state.cache.swap_remove(i);
                        c.buffer.destroy();
                    }
                }
                ff::av_buffer_unref(&mut pool_ref.0);
                pool_ref.0 = ff::av_buffer_ref(hw);
                if pool_ref.0.is_null() {
                    return Err("out of memory pinning hardware frame pool".into());
                }
                pool = frame_pool;
            }
        }

        let sid = frame.surface();
        let (frame_width, frame_height) = unsafe { ((*frame.0).width, (*frame.0).height) };
        let i = match state.cache.iter().position(|c| c.pool == pool && c.surface == sid) {
            Some(i) => i,
            None => {
                next_id += 1;
                let buffer = unsafe { import(&frame, &linux_dmabuf, &state.formats, &qh, next_id)? };
                state.cache.push(Cached { pool, surface: sid, id: next_id, buffer, held: None, retired: false });
                state.cache.len() - 1
            }
        };

        // Make sure the video engine has finished writing before display.
        if unsafe { vaSyncSurface(dec.va_display, sid) } != 0 {
            return Err("vaSyncSurface failed".into());
        }
        surface.attach(Some(&state.cache[i].buffer), 0, 0);
        surface.damage_buffer(0, 0, frame_width, frame_height);
        surface.frame(&qh, ());
        state.waiting_frame = true;
        surface.commit();
        state.cache[i].held = Some(frame);

        // Twice only: after setup (frame 90), and again once a whole video of
        // up to 10 s has looped (frame 330), to catch the rewind path.
        if shown < 330 {
            shown += 1;
            if shown == 90 || shown == 330 {
                release_startup_memory();
            }
        }

        // Absolute schedule without drift; after a pause, do not try to catch up.
        due += interval;
        let now = Instant::now();
        if due + interval < now {
            due = now;
        }
    }
}

fn main() {
    if let Err(e) = run() {
        eprintln!("vwall: {e}");
        std::process::exit(1);
    }
}


#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mp4_extension_is_case_insensitive() {
        assert!(has_mp4_extension(std::ffi::OsStr::new("clip.mp4")));
        assert!(has_mp4_extension(std::ffi::OsStr::new("clip.MP4")));
        assert!(has_mp4_extension(std::ffi::OsStr::new("clip.Mp4")));
    }

    #[test]
    fn non_mp4_paths_are_rejected() {
        assert!(!has_mp4_extension(std::ffi::OsStr::new("clip.mkv")));
        assert!(!has_mp4_extension(std::ffi::OsStr::new("clip")));
        assert!(!has_mp4_extension(std::ffi::OsStr::new(".mp4")));
    }

    #[test]
    fn duration_limits_are_enforced() {
        assert!(validate_duration_us(1).is_ok());
        assert!(validate_duration_us(10_000_000).is_ok());
        assert!(validate_duration_us(MAX_DURATION_US).is_ok());
        assert!(validate_duration_us(0).is_err());
        assert!(validate_duration_us(-1).is_err());
        assert!(validate_duration_us(MAX_DURATION_US + 1).is_err());
    }
}
