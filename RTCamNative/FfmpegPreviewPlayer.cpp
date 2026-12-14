#include "FfmpegPreviewPlayer.h"
#include "Logger.h"
#include <cstring> // memcpy

FfmpegPreviewPlayer::~FfmpegPreviewPlayer()
{
	stop();
}

void FfmpegPreviewPlayer::setVideoPath(LPCWSTR path)
{
	_url = (path != nullptr) ? path : L"";
	_hasStreamInfo = false;
}

void FfmpegPreviewPlayer::setWindowHandle(HWND hwnd)
{
	_renderer.SetWindow(hwnd);
}

int FfmpegPreviewPlayer::initialize()
{
	if (_url.empty())
	{
		DebugLog("FfmpegPreviewPlayer::initialize - no source configured");
		return -1;
	}

	_hasStreamInfo = false;
	FfmpegProbeInfo probe = FfmpegRtspSource::Probe(_url);
	if (!probe.valid)
	{
		DebugLog("FfmpegPreviewPlayer::initialize - probe failed");
		return -2;
	}

	_streamInfo = StreamInfo{};
	_streamInfo.width = probe.width;
	_streamInfo.height = probe.height;
	_streamInfo.fpsNum = probe.fpsNum;
	_streamInfo.fpsDen = probe.fpsDen;
	_streamInfo.subtype = GUID_NULL; // cosmetic: the Frame Server always outputs NV12
	_streamInfo.bitrate = 0;
	_hasStreamInfo = true;

	// Cache the human-readable connection characteristics for the UI table.
	_connInfo = ConnectionInfo{};
	_connInfo.bitrate = probe.bitrate;
	_connInfo.width = probe.width;
	_connInfo.height = probe.height;
	_connInfo.fpsNum = probe.fpsNum;
	_connInfo.fpsDen = probe.fpsDen;
	_connInfo.valid = 1;
	memcpy(_connInfo.container, probe.container, sizeof(_connInfo.container));
	memcpy(_connInfo.transport, probe.transport, sizeof(_connInfo.transport));
	memcpy(_connInfo.videoCodec, probe.videoCodec, sizeof(_connInfo.videoCodec));
	memcpy(_connInfo.profile, probe.profile, sizeof(_connInfo.profile));
	memcpy(_connInfo.pixelFormat, probe.pixelFormat, sizeof(_connInfo.pixelFormat));
	return 0;
}

int FfmpegPreviewPlayer::play()
{
	if (_url.empty())
		return -1;
	if (_playing.load())
		return 0;

	// Only start the renderer after a successful, geometry-checked probe.
	if (!_hasStreamInfo)
		return -2;
	const uint32_t w = _streamInfo.width;
	const uint32_t h = _streamInfo.height;

	// Start the renderer first so it is ready to consume frames the moment the
	// decode core begins delivering them. No fps cap: the preview shows every frame.
	_renderer.SetMaxFps(0);
	_renderer.Start();

	FfmpegRtspSource::FrameSink sink =
		[this](const uint8_t* y, int sy, const uint8_t* uv, int suv, uint32_t fw, uint32_t fh)
		{
			OnFrame(y, sy, uv, suv, fw, fh);
		};

	if (!_source.Start(_url, w, h, _streamInfo.fpsNum, _streamInfo.fpsDen, sink))
	{
		DebugLog("FfmpegPreviewPlayer::play - failed to start decode core");
		_renderer.Stop(); // unwind the render thread we just started
		return -2;
	}

	_playing.store(true);
	return 0;
}

int FfmpegPreviewPlayer::pause()
{
	// The preview has no clock to pause; MainForm never calls this in the live flow.
	return 0;
}

int FfmpegPreviewPlayer::stop()
{
	_source.Stop();       // joins the decode thread — no more OnFrame after this
	_playing.store(false);
	_renderer.Stop();     // then the render thread; releases the GDI objects/scaler
	return 0;
}

int FfmpegPreviewPlayer::getVideoStreamInfo(StreamInfo* pInfo, UINT32 maxCount, UINT32* count)
{
	if (!pInfo || !count)
		return E_INVALIDARG;

	if (_hasStreamInfo && maxCount >= 1)
	{
		pInfo[0] = _streamInfo;
		*count = 1;
	}
	else
	{
		*count = 0;
	}
	return S_OK;
}

int FfmpegPreviewPlayer::getPreviewStats(PreviewStats* pStats)
{
	if (!pStats)
		return E_INVALIDARG;

	const auto stats = _source.Stats();
	pStats->receivedFrames = stats.decoded;
	pStats->renderedFrames = _renderer.RenderedFrames();
	pStats->droppedFrames = stats.recoveryDrops + stats.failed;
	pStats->driftMs = stats.driftMs;
	pStats->lastRenderMs = _renderer.LastRenderMs();
	return S_OK;
}

int FfmpegPreviewPlayer::getConnectionInfo(ConnectionInfo* pInfo)
{
	if (!pInfo)
		return E_INVALIDARG;

	*pInfo = _connInfo; // valid==0 until initialize() has probed the source
	return S_OK;
}

// Decode thread: hand the frame to the renderer. Skipped (no copy at all) while the
// panel is hidden or the window minimized — the renderer would not draw it anyway.
void FfmpegPreviewPlayer::OnFrame(const uint8_t* y, int strideY, const uint8_t* uv, int strideUV,
                                  uint32_t w, uint32_t h)
{
	if (_renderer.WantsFrame())
		_renderer.Submit(y, strideY, uv, strideUV, w, h);
}
