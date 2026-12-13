#pragma once
#include <windows.h>
#include <string>
#include <atomic>
#include "FfmpegRtspSource.h"
#include "Nv12PanelRenderer.h"

// Stream geometry reported to the C# UI after probing the source. Mirrored
// byte-for-byte by RTVirtualCamera/VideoPlayerWrapper.cs::StreamInfo.
struct StreamInfo
{
	UINT32 width = 0;
	UINT32 height = 0;

	GUID subtype = GUID_NULL;

	UINT32 fpsNum = 0;
	UINT32 fpsDen = 0;

	UINT32 bitrate = 0;
};

// Human-readable connection characteristics of the current source, gathered once
// at initialize() from the FFmpeg probe and polled by the C# UI to fill the
// "Connessione" table. Mirrored byte-for-byte by
// RTVirtualCamera/VideoPlayerWrapper.cs::ConnectionInfo (CharSet.Ansi). The char[]
// fields are NUL-terminated ASCII/UTF-8 straight from libav (empty when unknown).
// int64 first so the following uint32s stay naturally aligned on both sides.
struct ConnectionInfo
{
	INT64  bitrate = 0;   // bits/s reported by libav (0 = unknown)
	UINT32 width = 0;
	UINT32 height = 0;
	UINT32 fpsNum = 0;
	UINT32 fpsDen = 0;
	INT32  valid = 0;     // 1 = the fields below are populated

	char container[64] = {};
	char transport[16] = {};
	char videoCodec[32] = {};
	char profile[48] = {};
	char pixelFormat[24] = {};
};

// Live diagnostics for the preview path, polled from the C# UI. Mirrored
// byte-for-byte by RTVirtualCamera/VideoPlayerWrapper.cs::PreviewStats.
struct PreviewStats
{
	unsigned long long receivedFrames; // frames delivered by the decoder
	unsigned long long renderedFrames; // frames actually blitted to the panel
	unsigned long long droppedFrames;  // frames skipped before render (0 here — the
	                                    // decode core already drops stale frames via
	                                    // its latency cap, so none reach the renderer)
	double driftMs;       // how far the last frame was behind live (FfmpegRtspSource
	                       // latency cap keeps this bounded, unlike the old MF path)
	double lastRenderMs;  // cost of the last NV12->BGRA convert + GDI blit (ms)
};

// FFmpeg-based preview player (replaces the old Media Foundation VideoPlayer/EVR).
// Owns an FfmpegRtspSource decode core; each decoded NV12 frame is drawn into the
// WinForms panel HWND by an Nv12PanelRenderer (NV12->BGRA + double-buffered GDI).
// Exposes the same C entry points the app already P/Invokes (see
// PreviewExports.cpp), so VideoPlayerWrapper.cs and MainForm are unchanged.
//
// Rendering is DECOUPLED from decoding: the decode thread (OnFrame) only hands the
// frame to the renderer's staging buffer; the renderer's own thread does the
// convert and the blit at its own pace. This keeps the per-frame convert+blit cost
// off the decode thread, which was throttling the receive rate below the source's
// fps on a 1080p60 stream. stop() joins the decode thread, then the renderer.
class FfmpegPreviewPlayer
{
public:
	FfmpegPreviewPlayer() = default;
	~FfmpegPreviewPlayer();
	FfmpegPreviewPlayer(const FfmpegPreviewPlayer&) = delete;
	FfmpegPreviewPlayer& operator=(const FfmpegPreviewPlayer&) = delete;

	void setVideoPath(LPCWSTR path);
	void setWindowHandle(HWND hwnd);

	// Probes the source (open + find_stream_info) and caches its geometry. Returns 0
	// on success, negative if the source can't be opened / has no video stream.
	int initialize();

	// Starts the decode+render loop against the current path. Returns 0 on success.
	int play();
	int pause();
	int stop();

	int getVideoStreamInfo(StreamInfo* pInfo, UINT32 maxCount, UINT32* count);
	int getPreviewStats(PreviewStats* pStats);

	// Returns the connection characteristics cached by initialize(). 0 on success,
	// E_INVALIDARG if pInfo is null. When the source has not been probed yet the
	// struct is returned with valid=0.
	int getConnectionInfo(ConnectionInfo* pInfo);

	void updateVideoPosition() {} // GDI path re-reads the client rect each frame

	bool getIsPlaying() const { return _playing.load(); }
	bool getIsPaused()  const { return false; }

	// Which RTSP transport is actually carrying the preview's frames right now:
	// 0 = not connected, 1 = UDP, 2 = TCP (see FfmpegRtspSource::ActiveTransport).
	int getActiveTransport() const { return _source.ActiveTransport(); }

	// Measured received video bitrate in bits/s (0 until measured / disconnected).
	long long getBitrateBps() const { return (long long)_source.BitrateBps(); }

	// Live connection state (see FfmpegRtspSource::State and friends); the optional
	// outputs receive the attempt / disconnect counters and the last AVERROR code.
	int getConnectionState(uint32_t* attemptOut, uint32_t* disconnectsOut, int* lastErrorOut) const
	{
		if (attemptOut)     *attemptOut     = _source.ConnectAttempt();
		if (disconnectsOut) *disconnectsOut = _source.Disconnects();
		if (lastErrorOut)   *lastErrorOut   = _source.LastError();
		return (int)_source.State();
	}

private:
	// Sink callback (decode thread): hand the NV12 frame to the renderer (a memcpy
	// into its staging buffer, skipped while the panel is hidden/minimized).
	void OnFrame(const uint8_t* y, int strideY, const uint8_t* uv, int strideUV,
	             uint32_t w, uint32_t h);

	std::wstring _url;

	StreamInfo _streamInfo;
	bool _hasStreamInfo = false;

	ConnectionInfo _connInfo; // filled by initialize() from the FFmpeg probe

	FfmpegRtspSource _source;
	std::atomic<bool> _playing{ false };

	Nv12PanelRenderer _renderer; // draws into the panel on its own thread

	// --- Live stats (decode thread writes, UI thread reads) -------------------
	std::atomic<unsigned long long> _received{ 0 };  // frames delivered by the decoder
};
