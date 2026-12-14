// C exports for the FFmpeg receive engine's user-space producer, called from the
// C# app (P/Invoke, VirtualCameraWrapper). A single process-wide producer instance
// is enough: the app runs one virtual camera at a time. Compiled native (no /clr)
// because it pulls in the libav headers via FfmpegRtspSource.
#include <windows.h>
#include <cstdint>
#include <mutex>
#include <evntprov.h>
#include <cwchar>
#pragma comment(lib, "advapi32.lib")
#include "FfmpegRtspSource.h"
#include "FrameChannelWriter.h"
#include "Nv12PanelRenderer.h"

extern "C" {
#include <libavutil/avutil.h>
}

namespace
{
	// Only lifecycle calls take this lock. The decoder must be able to finish
	// a pending write while Stop waits for it, and stats read atomics directly.
	std::mutex g_lifecycle;
	// The writer that pushes decoded NV12 into the frame shared memory the Frame
	// Server reads. Owned here (not by FfmpegRtspSource) so the same decode core can
	// serve the preview with a different sink. The mapping is CREATED by the Frame
	// Server; EnsureOpen() just opens it for writing once it exists.
	FrameChannelWriter g_writer;

	// Live view: shows the frames the producer is sending to the virtual camera in the
	// app's video panel (the producer replaces the preview, which is stopped while the
	// camera runs). It taps the slot just written — no second RTSP connection or
	// decode — and only when the renderer wants a frame: capped at kLiveViewMaxFps and
	// never while the panel is hidden or the window minimized, so a minimized app pays
	// nothing. The copy happens on the decode thread before the slot is published, the
	// convert+blit on the renderer's own thread.
	constexpr uint32_t kLiveViewMaxFps = 15;
	Nv12PanelRenderer g_liveView;
	// Same ETW provider as VirtualCamera/WinTrace.cpp. Register before
	// starting the decoder, release only after joining it.
	struct DeliveryTrace
	{
		REGHANDLE handle = 0;
		LARGE_INTEGER frequency{};
		int64_t conversionStart = 0;

		void Enable()
		{
			wchar_t flag[8]{};
			const DWORD n = GetEnvironmentVariableW(L"RTVCAM_TRACE", flag, _countof(flag));
			if (handle || !n || n >= _countof(flag) || flag[0] == L'0')
				return;
			const GUID provider = { 0x964d4572,0xadb9,0x4f3a,{0x81,0x70,0xfc,0xbe,0xce,0xc2,0x74,0x67} };
			QueryPerformanceFrequency(&frequency);
			EventRegister(&provider, nullptr, nullptr, &handle);
		}

		void Disable()
		{
			if (handle) EventUnregister(handle);
			handle = 0;
		}

		~DeliveryTrace() { Disable(); }

		int64_t Now() const
		{
			if (!handle) return 0;
			LARGE_INTEGER t{};
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}
	} g_trace;

	// Destroy the producer before its writer and renderer.
	FfmpegRtspSource g_producer;

	// Planes of the slot currently being written (decode thread only, between
	// acquire and release).
	uint8_t* g_slotData[2] = {};
	int g_slotLinesize[2] = {};
	uint32_t g_slotW = 0, g_slotH = 0;
}

extern "C" {

	// Starts (or restarts) the user-space RTSP→NV12→shared-memory producer.
	// width/height must match the VCamConfig geometry sent to the Frame Server.
	// Returns 0 on success, -1 on failure.
	__declspec(dllexport) int VCam_StartFfmpegProducer(
		const wchar_t* url, uint32_t width, uint32_t height, uint32_t fpsNum, uint32_t fpsDen)
	{
		if (!url) return -1;
		std::lock_guard<std::mutex> lock(g_lifecycle);
		g_producer.Stop();
		g_liveView.Stop();
		g_liveView.SetWindow(nullptr);
		g_writer.Close();

		g_trace.Enable();
		// Target: decode/scale each frame straight into the next shared-memory ring slot
		// (no intermediate NV12 buffer + memcpy), then publish it — or drop the slot if
		// the conversion failed.
		FfmpegRtspSource::FrameTarget target;
		if (g_trace.handle)
		{
			target.traceRecovery = [](const wchar_t* phase)
			{
				const auto stats = g_producer.Stats();
				wchar_t message[384];
				swprintf_s(message, L"RTVCAM recovery phase=%ls qpc=%lld driftMs=%.0f decoded=%llu "
					L"published=%llu recoveryDrops=%llu failed=%llu packets=%llu disconnects=%u",
					phase, g_trace.Now(), stats.driftMs, stats.decoded, stats.published,
					stats.recoveryDrops, stats.failed, stats.skippedPackets, g_producer.Disconnects());
				EventWriteString(g_trace.handle, 0, 0, message);
			};
		}
		target.acquire = [](uint32_t w, uint32_t h, uint8_t* data[2], int linesize[2])
		{
			if (!g_writer.EnsureOpen() || !g_writer.BeginWrite(w, h, data, linesize))
				return false;
			g_slotData[0] = data[0];
			g_slotData[1] = data[1];
			g_slotLinesize[0] = linesize[0];
			g_slotLinesize[1] = linesize[1];
			g_slotW = w;
			g_slotH = h;
			g_trace.conversionStart = g_trace.Now();
			return true;
		};
		target.release = [](bool publish)
		{
			if (!publish)
			{
				g_writer.AbortWrite();
				return false;
			}

			const auto converted = g_trace.Now();
			bool throttled = false;
			const bool copy = g_liveView.WantsFrame(&throttled);
			const auto checked = g_trace.Now();
			if (copy)
				g_liveView.Submit(g_slotData[0], g_slotLinesize[0], g_slotData[1], g_slotLinesize[1],
				                  g_slotW, g_slotH);
			const auto submitted = copy ? g_trace.Now() : checked;
			FrameChannelWriter::CommitInfo info{};
			const bool committed = g_writer.CommitWrite(g_trace.handle ? &info : nullptr);
			if (g_trace.handle)
			{
				wchar_t message[512];
				swprintf_s(message, L"RTVCAM commit session=%llu seq=%llu hz=%lld start=%lld converted=%lld "
					L"checked=%lld submitted=%lld commit=%lld panel=%ls ok=%d",
					info.session, info.frameSeq, g_trace.frequency.QuadPart, g_trace.conversionStart,
					converted, checked, submitted, info.qpc, copy ? L"copy" : throttled ? L"cap" : L"hidden", int(committed));
				EventWriteString(g_trace.handle, 0, 0, message);
			}
			return committed;
		};

		return g_producer.Start(std::wstring(url), width, height, fpsNum, fpsDen, std::move(target)) ? 0 : -1;
	}

	__declspec(dllexport) int VCam_StopFfmpegProducer()
	{
		std::lock_guard<std::mutex> lock(g_lifecycle);
		g_producer.Stop();
		g_trace.Disable();
		g_writer.Close();
		g_liveView.Stop();
		g_liveView.SetWindow(nullptr);
		return 0;
	}

	// Shows the producer's frames in the given window (the app's video panel), or
	// stops showing them with hwnd = null. Call from the UI thread after the producer
	// started; VCam_StopFfmpegProducer also stops it. The last frame stays on the
	// panel until the app repaints it.
	__declspec(dllexport) void VCam_SetLiveViewWindow(HWND hwnd)
	{
		std::lock_guard<std::mutex> lock(g_lifecycle);
		if (hwnd && g_producer.IsRunning())
		{
			g_liveView.SetWindow(hwnd);
			g_liveView.SetMaxFps(kLiveViewMaxFps);
			g_liveView.Start();
		}
		else
		{
			g_liveView.Stop();
			g_liveView.SetWindow(nullptr);
		}
	}

	__declspec(dllexport) int VCam_GetProducerStats(ProducerStats* stats)
	{
		if (!stats || !g_producer.IsRunning()) return -1;
		*stats = g_producer.Stats();
		return 0;
	}

	// Cumulative frames decoded+published by the producer since the last Start.
	// Returns 0 on success, -1 if no producer exists.
	__declspec(dllexport) int VCam_GetFfmpegProducerFrames(uint64_t* framesOut)
	{
		if (!framesOut) return -1;
		if (!g_producer.IsRunning()) { *framesOut = 0; return -1; }
		*framesOut = g_producer.Stats().published;
		return 0;
	}

	// 1 if the producer's last frame was hardware-decoded (d3d11va), 0 if software
	// or no producer.
	__declspec(dllexport) int VCam_IsFfmpegProducerHardware()
	{
		return (g_producer.IsRunning() && g_producer.IsHardware()) ? 1 : 0;
	}

	// Process-wide FFmpeg engine options, set from the app's settings dialog. They
	// configure the shared FfmpegRtspSource statics, so they apply to both the preview
	// and the producer, and take effect the next time a connection is opened.
	// mode: 0 = Auto (UDP preferred, TCP fallback), 1 = UDP only, 2 = TCP only.
	__declspec(dllexport) void VCam_SetRtspTransport(int mode)
	{
		RtspTransport t = RtspTransport::Auto;
		if (mode == (int)RtspTransport::Udp) t = RtspTransport::Udp;
		else if (mode == (int)RtspTransport::Tcp) t = RtspTransport::Tcp;
		FfmpegRtspSource::SetTransportPreference(t);
	}

	// enabled != 0 lets the decoder use d3d11va (GPU); 0 forces software decode.
	__declspec(dllexport) void VCam_SetHardwareDecode(int enabled)
	{
		FfmpegRtspSource::SetHardwareDecodeEnabled(enabled != 0);
	}

	// RTSP socket timeout (libav "timeout", µs on the wire), in milliseconds. Also the
	// engine's read-watchdog period (see FfmpegRtspSource::SetSocketTimeoutMs).
	__declspec(dllexport) void VCam_SetSocketTimeoutMs(int ms)
	{
		FfmpegRtspSource::SetSocketTimeoutMs(ms);
	}

	// RTP jitter/reorder buffer depth (libav "reorder_queue_size"), in packets.
	__declspec(dllexport) void VCam_SetReorderQueue(int packets)
	{
		FfmpegRtspSource::SetReorderQueueSize(packets);
	}

	// UDP receive buffer for the RTSP transport (libav "buffer_size"), in bytes.
	// 0 leaves libav's default. Absorbs high-bitrate packet bursts (anti green-bands).
	__declspec(dllexport) void VCam_SetUdpBufferSize(int bytes)
	{
		FfmpegRtspSource::SetUdpBufferSize(bytes);
	}

	// Demuxer max reorder delay (libav "max_delay"), in milliseconds. 0 = lowest latency.
	__declspec(dllexport) void VCam_SetMaxDelayMs(int ms)
	{
		FfmpegRtspSource::SetMaxDelayMs(ms);
	}

	// Latency cap: resync-to-live threshold in milliseconds.
	__declspec(dllexport) void VCam_SetLatencyCapMs(int ms)
	{
		FfmpegRtspSource::SetMaxLagMs(ms);
	}

	// Which RTSP transport is actually carrying the producer's frames right now:
	// 0 = not connected, 1 = UDP, 2 = TCP. Definitive even in Auto mode.
	__declspec(dllexport) int VCam_GetActiveTransport()
	{
		return g_producer.IsRunning() ? g_producer.ActiveTransport() : 0;
	}

	// Measured received video bitrate in bits/s (0 if no producer / not yet measured).
	__declspec(dllexport) long long VCam_GetFfmpegProducerBitrate()
	{
		return g_producer.IsRunning() ? (long long)g_producer.BitrateBps() : 0;
	}

	// Live connection state of the producer (FfmpegRtspSource::ConnectionState as
	// int: 0 idle, 1 connecting, 2 streaming, 3 reconnecting). Optional outputs:
	// attemptOut = number of the connection attempt in progress since frames last
	// flowed (0 while streaming); disconnectsOut = how many times an established
	// stream broke this session; lastErrorOut = last AVERROR code (0 = none). The UI
	// polls this to show "connection lost, retrying (attempt N)".
	__declspec(dllexport) int VCam_GetProducerConnectionState(
		uint32_t* attemptOut, uint32_t* disconnectsOut, int* lastErrorOut)
	{
		if (attemptOut)     *attemptOut     = g_producer.IsRunning() ? g_producer.ConnectAttempt() : 0;
		if (disconnectsOut) *disconnectsOut = g_producer.IsRunning() ? g_producer.Disconnects()    : 0;
		if (lastErrorOut)   *lastErrorOut   = g_producer.IsRunning() ? g_producer.LastError()      : 0;
		return g_producer.IsRunning() ? (int)g_producer.State() : (int)ConnectionState::Idle;
	}

	// Version string of the FFmpeg libraries actually loaded (e.g. "9.1"), for the
	// About dialog / license notice. Static storage owned by libavutil; never null.
	__declspec(dllexport) const char* VCam_GetFfmpegVersion()
	{
		return av_version_info();
	}

} // extern "C"
