#pragma once
#include <cstdint>
#include <string>
#include <thread>
#include <atomic>
#include <functional>
#include <limits>

// App-local P/Invoke ABI. Counters span reconnects until the next Start.
struct ProducerStats
{
	uint64_t decoded, published, recoveryDrops, failed, skippedPackets;
	double driftMs;
};
static_assert(sizeof(ProducerStats) == 48, "ProducerStats ABI");

// Geometry/codec probed from an RTSP source without starting a decode session.
// POD only — no libav types leak into this header, so managed (/clr) callers can
// include it if needed. Filled by FfmpegRtspSource::Probe (valid=false on failure).
// The char[] fields carry the human-readable connection characteristics shown in
// the UI (container/transport/codec/profile/pixel format); they are short ASCII/
// UTF-8 strings straight from libav, NUL-terminated, empty when unknown.
struct FfmpegProbeInfo
{
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t fpsNum = 0;
	uint32_t fpsDen = 0;
	int      codecId = 0;   // AVCodecID as int (0 = none/unknown)
	int64_t  bitrate = 0;   // bits/s reported by libav (0 = unknown, common for live RTSP)
	bool     valid = false;

	char container[64] = {};    // demuxer long name (e.g. "RTSP input", "QuickTime / MOV")
	char transport[16] = {};    // "TCP"/"UDP" for RTSP, empty otherwise
	char videoCodec[32] = {};   // e.g. "h264", "hevc"
	char profile[48] = {};      // e.g. "High", "Main 10" (empty if unknown)
	char pixelFormat[24] = {};  // e.g. "yuv420p", "yuvj420p"
};

// Preferred RTSP lower transport, chosen by the user in the settings dialog and
// applied the next time a connection is opened (preview or producer). Values are
// part of the P/Invoke ABI (RTVirtualCamera settings) — keep them in sync.
enum class RtspTransport : int
{
	Auto = 0, // UDP preferred, TCP fallback ("udp+tcp")
	Udp  = 1, // force UDP only
	Tcp  = 2, // force TCP only
};

// Live connection state of a decode session, published by the decode thread and
// polled by the UI (preview and producer alike) so the app can show "connection
// lost, retrying (attempt N)" instead of silently freezing. Values are part of the
// P/Invoke ABI (VirtualCameraWrapper / VideoPlayerWrapper mirror them).
enum class ConnectionState : int
{
	Idle         = 0, // not started / stopped
	Connecting   = 1, // first connection of the session not established yet
	Streaming    = 2, // frames are flowing
	Reconnecting = 3, // connection was lost after streaming; retrying
};

// User-space RTSP receiver for the (now single) FFmpeg engine. Runs entirely in
// the app process (RTCamNative): opens the RTSP URL with libavformat, decodes
// H.264/H.265 with libavcodec (GPU via d3d11va when available, else software),
// scales/converts each frame to NV12 with libswscale, and hands it to a caller-
// supplied sink. Two consumers share this one class:
//   - the virtual-camera producer (FfmpegExports): sink writes NV12 into the
//     frame shared memory the Frame Server reads (Shared/VCamFrameChannel.h);
//   - the preview (FfmpegPreviewPlayer): sink renders NV12 into the WinForms panel.
// They never run at the same time (the preview stops when the camera starts), so a
// single RTSP connection is open at a time.
//
// One background thread owns the whole decode loop and reconnects on its own if
// the stream drops, until Stop(). Because it lives in the app process, the virtual
// camera only has live frames while the app is running — by design (see CLAUDE.md);
// the Frame Server falls back to the synthetic frame when the heartbeat goes stale.
class FfmpegRtspSource
{
public:
	// Called on the decode thread for each decoded+scaled NV12 frame. y points at
	// the Y plane (h rows of strideY bytes), uv at the interleaved UV plane (h/2
	// rows of strideUV bytes). w/h are the target size passed to Start().
	using FrameSink = std::function<void(const uint8_t* y, int strideY,
	                                     const uint8_t* uv, int strideUV,
	                                     uint32_t w, uint32_t h)>;

	// Alternative to FrameSink: a caller-owned NV12 destination the decode thread
	// writes into directly (no intermediate buffer + copy). For each frame, acquire
	// is asked for a w x h NV12 destination (Y plane in data[0], interleaved UV in
	// data[1], strides in linesize[]); returning false means "not ready, drop this
	// frame" (it still counts as decoded). If acquired, the frame is downloaded
	// (d3d11va) or scaled into it and release(publish) is called exactly once:
	// publish=true on success, false if the conversion failed. Returns true only after commit.
	struct FrameTarget
	{
		std::function<bool(uint32_t w, uint32_t h, uint8_t* data[2], int linesize[2])> acquire;
		std::function<bool(bool publish)> release;
		std::function<void(const wchar_t* phase)> traceRecovery; // optional ETW diagnostics
	};

	FfmpegRtspSource() = default;
	~FfmpegRtspSource();
	FfmpegRtspSource(const FfmpegRtspSource&) = delete;
	FfmpegRtspSource& operator=(const FfmpegRtspSource&) = delete;

	// targetWidth/Height are the size every emitted NV12 frame is scaled to. For the
	// producer they must match the geometry the Frame Server used to size the frame
	// mapping; for the preview they are the source's native size. Starts the decode
	// thread; returns false if already running or the args are invalid.
	bool Start(const std::wstring& rtspUrl, uint32_t targetWidth, uint32_t targetHeight,
	           uint32_t fpsNum, uint32_t fpsDen, FrameSink sink);
	// Same, but frames go straight into a caller-owned destination (see FrameTarget);
	// the virtual-camera producer uses this to decode into the shared-memory slot.
	bool Start(const std::wstring& rtspUrl, uint32_t targetWidth, uint32_t targetHeight,
	           uint32_t fpsNum, uint32_t fpsDen, FrameTarget target);

	// Signals the decode thread (interrupting any blocking libav call) and joins it.
	void Stop();

	bool IsRunning() const { return _running.load(); }

	bool IsHardware() const { return _hwActive.load(); }

	ProducerStats Stats() const
	{
		const auto lag = _lastLagMs.load();
		return { _framesDecoded.load(), _published.load(), _recoveryDrops.load(),
			_failed.load(), _skippedPackets.load(),
			lag == INT64_MIN ? std::numeric_limits<double>::quiet_NaN() : double(lag) };
	}

	// Measured received video bitrate in bits/s, averaged over a ~1s window. Unlike the
	// SDP-advertised bitrate (usually absent on live RTSP, hence the probe reports 0),
	// this is computed from the actual demuxed packet sizes. 0 until the first window
	// completes or when the connection is down.
	int64_t BitrateBps() const { return _bitrateBps.load(); }

	// Which RTSP lower transport is actually carrying frames right now, as an
	// RtspTransport value cast to int: 0 = not connected / no frame yet, 1 = UDP,
	// 2 = TCP. Unlike TransportPreference() this reflects reality — in Auto mode the
	// decode loop probes UDP first and falls back to TCP itself, so the value is
	// definitive once frames flow. Reset to 0 whenever the connection drops.
	int ActiveTransport() const { return _activeTransport.load(); }

	// Connection state machine (see ConnectionState). `attempt` is the number of the
	// connection attempt currently in progress since the last time frames flowed (1
	// = first try; grows while the source stays unreachable; 0 while Streaming).
	// `disconnects` counts how many times an established stream broke this session.
	// Cheap atomics — polled from the UI timer.
	ConnectionState State() const { return (ConnectionState)_connState.load(); }
	uint32_t ConnectAttempt() const { return _connectAttempt.load(); }
	uint32_t Disconnects() const { return _disconnects.load(); }
	// Last libav error (AVERROR code, negative) that ended a connection attempt or a
	// running stream; 0 if none yet. Diagnostics only.
	int LastError() const { return _lastError.load(); }

	// Opens the URL just long enough to read geometry/codec, then closes it.
	// Blocking (bounded by the RTSP socket timeout); safe to call before Start().
	static FfmpegProbeInfo Probe(const std::wstring& rtspUrl);

	// Process-wide engine options, set from the settings dialog before a session
	// starts and read by every new connection (Probe + DecodeLoop). Thread-safe;
	// changing them does not affect a connection already open — they take effect on
	// the next preview/producer start (or the next reconnect). Defaults below.
	static void SetTransportPreference(RtspTransport t);   // default Auto
	static RtspTransport TransportPreference();
	static void SetHardwareDecodeEnabled(bool enabled);    // default on
	static bool HardwareDecodeEnabled();

	// Socket timeout for the RTSP connection (libav "timeout" — the old "stimeout"
	// name no longer exists in libav ≥ 5 and was being silently ignored), in
	// milliseconds. It also drives our own read watchdog (see InterruptCb): a
	// connection that delivers nothing for this long is torn down and reconnected.
	// That is what bounds how long a dead UDP attempt blocks before Auto falls back
	// to TCP, and how fast a silently vanished camera (no RST/FIN) is noticed.
	static void SetSocketTimeoutMs(int ms);                // default 5000
	static int  SocketTimeoutMs();

	// RTP jitter/reorder buffer depth (libav "reorder_queue_size"), in packets. 0
	// disables it (lowest latency, but UDP reordering then shreds the picture); a
	// larger window tolerates the packet bursts of a high-bitrate stream without
	// dropping reordered packets (the "green bands" failure). Ignored effectively on TCP.
	static void SetReorderQueueSize(int packets);          // default 512
	static int  ReorderQueueSize();

	// Underlying UDP receive buffer for the RTSP transport (libav "buffer_size"), in
	// bytes. The Windows default socket buffer (~64 KB) overflows on the bursts of a
	// high-bitrate 1080p stream, so the kernel silently drops datagrams → missing
	// slices → green bands. A few MB absorbs the bursts. 0 leaves libav's default.
	static void SetUdpBufferSize(int bytes);               // default 2 MB
	static int  UdpBufferSize();

	// Demuxer max reorder delay (libav "max_delay"), in milliseconds. 0 keeps output
	// as-soon-as-decoded (lowest latency); a small value gives the reorder buffer room
	// to wait for late/out-of-order packets, trading a little latency for robustness.
	static void SetMaxDelayMs(int ms);                     // default 0
	static int  MaxDelayMs();

	// Latency cap: when a decoded frame falls more than this many ms behind live, the
	// decode loop resyncs (drops to the next keyframe). Lower = tighter latency but
	// more visible jumps on a slow source; higher = smoother but laggier.
	static void SetMaxLagMs(int ms);                       // default 350
	static int  MaxLagMs();

private:
	// Common tail of both Start overloads (after _sink/_target is set).
	bool StartThread(const std::wstring& rtspUrl, uint32_t targetWidth, uint32_t targetHeight);
	void DecodeLoop(std::string url, uint32_t targetW, uint32_t targetH);
	// libav interrupt callback: returns non-zero to abort a blocking call when _stop
	// is set OR the current watchdog deadline (_ioDeadlineTick, GetTickCount64 ms; 0 =
	// none) has passed. libav polls it every ~100 ms inside every blocking network
	// call (connect, RTSP handshake, UDP poll, TCP recv), so this bounds every wait in
	// the decode loop independently of which demuxer option names this libav honors.
	static int InterruptCb(void* opaque);
	// Arms / disarms the watchdog deadline for the next blocking libav call.
	void ArmWatchdog(uint32_t timeoutMs);
	void DisarmWatchdog() { _ioDeadlineTick.store(0); }
	// Sleeps up to `ms` before the next reconnect attempt, returning early on Stop().
	void SleepInterruptible(uint32_t ms);
	// Records the end of a connection attempt / stream (error code + state transition).
	void NoteConnectionLost(int avError, bool wasStreaming);

	std::thread _thread;
	std::atomic<bool> _stop{ false };
	std::atomic<bool> _running{ false };
	std::atomic<uint64_t> _ioDeadlineTick{ 0 }; // watchdog deadline for InterruptCb (0 = off)
	std::atomic<int> _connState{ 0 };           // ConnectionState (see State())
	std::atomic<uint32_t> _connectAttempt{ 0 }; // see ConnectAttempt()
	std::atomic<uint32_t> _disconnects{ 0 };    // see Disconnects()
	std::atomic<int> _lastError{ 0 };           // see LastError()
	std::atomic<uint64_t> _framesDecoded{ 0 };
	std::atomic<bool> _hwActive{ false };
	std::atomic<uint64_t> _published{ 0 }, _recoveryDrops{ 0 }, _failed{ 0 }, _skippedPackets{ 0 };
	std::atomic<int64_t> _lastLagMs{ INT64_MIN };
	std::atomic<int64_t> _bitrateBps{ 0 };  // measured received video bitrate (see BitrateBps)
	std::atomic<int> _activeTransport{ 0 }; // 0 none, 1 UDP, 2 TCP (see ActiveTransport)
	FrameSink _sink;       // preview path (intermediate NV12 buffer + callback)
	FrameTarget _target;   // producer path (direct write); exactly one of the two is set
};
