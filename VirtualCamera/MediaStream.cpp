#include "pch.h"
#include "Undocumented.h"
#include "Tools.h"
#include "EnumNames.h"
#include "MFTools.h"
#include "MediaStream.h"
#include "VCamMediaSource.h"
#include "StatsPublisher.h"
#include "FrameChannelReader.h"
#include <mfreadwrite.h>
#include <mfapi.h>

static INT64 TraceQpc()
{
	if (!WinTraceEnabled()) return 0;
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	return now.QuadPart;
}

HRESULT MediaStream::BuildFrameTypeNV12(wil::com_ptr_nothrow<IMFMediaType>& nv12Type)
{
	HRESULT hr;

	hr = MFCreateMediaType(&nv12Type);
	RETURN_IF_FAILED(hr);

	hr = nv12Type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	RETURN_IF_FAILED(hr);

	hr = nv12Type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
	RETURN_IF_FAILED(hr);
	this->_format = MFVideoFormat_NV12;

	// Progressive video
	hr = nv12Type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	RETURN_IF_FAILED(hr);

	// Webcam-like stream
	hr = nv12Type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
	RETURN_IF_FAILED(hr);

	hr = nv12Type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
	RETURN_IF_FAILED(hr);

	// --------------------------------------------------------------------
	// Frame geometry
	// --------------------------------------------------------------------
	hr = MFSetAttributeSize(nv12Type.get(), MF_MT_FRAME_SIZE, _videoWidth, _videoHeight);
	RETURN_IF_FAILED(hr);

	hr = MFSetAttributeRatio(nv12Type.get(), MF_MT_FRAME_RATE, _hintFpsNum, _hintFpsDen);
	RETURN_IF_FAILED(hr);

	hr = MFSetAttributeRatio(nv12Type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
	RETURN_IF_FAILED(hr);

	// --------------------------------------------------------------------
	// Sample size
	// NV12 = width * height * 3 / 2
	// --------------------------------------------------------------------
	const UINT32 sampleSize = (_videoWidth * _videoHeight * 3) / 2;
	hr = nv12Type->SetUINT32(MF_MT_SAMPLE_SIZE, sampleSize);
	RETURN_IF_FAILED(hr);

	// --------------------------------------------------------------------
	// Optional bitrate hint
	//
	// Raw NV12 webcam streams do not really use bitrate,
	// but some consumers expect a reasonable value.
	// --------------------------------------------------------------------
	const UINT32 approxBitrate = _videoWidth * _videoHeight * 12 * _hintFpsNum / max(1u, _hintFpsDen);
	hr = nv12Type->SetUINT32(MF_MT_AVG_BITRATE, approxBitrate);
	RETURN_IF_FAILED(hr);

	// --------------------------------------------------------------------
// IMPORTANT:
// DO NOT set MF_MT_DEFAULT_STRIDE manually.
//
// Real stride depends on:
// - decoder
// - GPU alignment
// - D3D texture allocation
//
// Width != stride in general.
// --------------------------------------------------------------------
	WINTRACE(
		L"BuildDescriptor - advertised: "
		L"NV12 %ux%u @ %u/%u sample=%u",
		_videoWidth,
		_videoHeight,
		_hintFpsNum,
		_hintFpsDen,
		sampleSize);
	return S_OK;
}

// Builds or rebuilds _descriptor using the current _videoWidth/_videoHeight/_hintFpsNum/_hintFpsDen/_format.
HRESULT MediaStream::BuildDescriptor()
{
	wil::com_ptr_nothrow<IMFStreamDescriptor> newDesc;
	wil::com_ptr_nothrow<IMFMediaTypeHandler> handler;
	wil::com_ptr_nothrow<IMFMediaType> nv12Type;
	IMFMediaType* rawType;
	HRESULT hr;

	hr = BuildFrameTypeNV12(nv12Type);
	RETURN_IF_FAILED(hr);

	rawType = nv12Type.get();
	hr = MFCreateStreamDescriptor(_index, 1, &rawType, &newDesc);
	RETURN_IF_FAILED_MSG(hr, "MFCreateStreamDescriptor failed");

	hr = newDesc->GetMediaTypeHandler(&handler);
	RETURN_IF_FAILED(hr);

	hr = handler->SetCurrentMediaType(nv12Type.get());
	RETURN_IF_FAILED(hr);

	_descriptor = std::move(newDesc);
	return S_OK;
}

HRESULT MediaStream::Initialize(IMFMediaSource* source, int index)
{
	RETURN_HR_IF_NULL(E_POINTER, source);
	_source = source;
	_index = index;

	RETURN_IF_FAILED(SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE));
	RETURN_IF_FAILED(SetUINT32(MF_DEVICESTREAM_STREAM_ID, index));
	RETURN_IF_FAILED(SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1));
	RETURN_IF_FAILED(SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes::MFFrameSourceTypes_Color));

	RETURN_IF_FAILED(MFCreateEventQueue(&_queue));

	RETURN_IF_FAILED(BuildDescriptor());

	return S_OK;
}

// Copies a contiguous NV12 source (Y plane of `height` rows at `srcPitch`, then the
// interleaved UV plane of `height/2` rows at `srcPitch`, starting at src + srcPitch*height)
// into the destination buffer, honoring the dest's real pitch. The source is the
// shared-memory slot the app producer filled (system memory), so the copy is CPU.
// With the diagnostic overlay on, `overlayValue` is burned into the 2D destination
// while it is still locked (no second lock/unlock round-trip).
HRESULT MediaStream::CopyNv12ToSample(IMFMediaBuffer* dstBuffer, const BYTE* src, LONG srcPitch, UINT32 width, UINT32 height, UINT64 overlayValue)
{
	RETURN_HR_IF_NULL(E_POINTER, dstBuffer);
	RETURN_HR_IF_NULL(E_POINTER, src);
	RETURN_HR_IF(E_INVALIDARG, srcPitch < (LONG)width || ((width | height) & 1) != 0);
	const DWORD cbExpected = width * height * 3 / 2; // NV12

	auto copyPlanes = [&](BYTE* y, LONG pitch) -> HRESULT {
		BYTE* uv = y + (size_t)pitch * height;
		RETURN_IF_FAILED(MFCopyImage(y, pitch, src, srcPitch, width, height));
		RETURN_IF_FAILED(MFCopyImage(uv, pitch, src + (size_t)srcPitch * height, srcPitch, width, height / 2));
		if (_overlayEnabled)
			DrawOverlayCounter(y, uv, pitch, overlayValue);
		return S_OK;
	};

	BYTE* scan = nullptr;
	DWORD capacity = 0;
	HRESULT copy, unlock;
	wil::com_ptr_nothrow<IMF2DBuffer> dst2D;
	if (SUCCEEDED(dstBuffer->QueryInterface(IID_PPV_ARGS(&dst2D))))
	{
		// Prefer a write-only lock to avoid reading the GPU texture back.
		wil::com_ptr_nothrow<IMF2DBuffer2> sized;
		BYTE* start = nullptr;
		LONG pitch = 0;
		if (SUCCEEDED(dst2D->QueryInterface(IID_PPV_ARGS(&sized))))
		{
			RETURN_IF_FAILED(sized->Lock2DSize(MF2DBuffer_LockFlags_Write, &scan, &pitch, &start, &capacity));
		}
		else
		{
			RETURN_IF_FAILED(dst2D->Lock2D(&scan, &pitch));
		}
		const bool fits = pitch >= (LONG)width && (!sized ||
			(scan >= start && (size_t)(scan - start) + (UINT64)pitch * height * 3 / 2 <= capacity));
		copy = fits ? copyPlanes(scan, pitch) : MF_E_BUFFERTOOSMALL;
		unlock = dst2D->Unlock2D();
	}
	else
	{
		RETURN_IF_FAILED(dstBuffer->Lock(&scan, &capacity, nullptr));
		copy = capacity >= cbExpected ? copyPlanes(scan, (LONG)width) : MF_E_BUFFERTOOSMALL;
		unlock = dstBuffer->Unlock();
	}
	RETURN_IF_FAILED(copy);
	RETURN_IF_FAILED(unlock);
	return dstBuffer->SetCurrentLength(cbExpected);
}

namespace
{
	// Compact 5x7 bitmap font for digits 0-9. Each row is the low 5 bits, MSB = leftmost.
	static const uint8_t kDigitFont[10][7] = {
		{ 0x0E,0x11,0x13,0x15,0x19,0x11,0x0E }, // 0
		{ 0x04,0x0C,0x04,0x04,0x04,0x04,0x0E }, // 1
		{ 0x0E,0x11,0x01,0x02,0x04,0x08,0x1F }, // 2
		{ 0x1F,0x02,0x04,0x02,0x01,0x11,0x0E }, // 3
		{ 0x02,0x06,0x0A,0x12,0x1F,0x02,0x02 }, // 4
		{ 0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E }, // 5
		{ 0x06,0x08,0x10,0x1E,0x11,0x11,0x0E }, // 6
		{ 0x1F,0x01,0x02,0x04,0x08,0x08,0x08 }, // 7
		{ 0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E }, // 8
		{ 0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C }, // 9
	};

	// Draws `text` (digits only) into an NV12 frame: a dark box (Y=16, UV neutral) with
	// white glyphs (Y=235), top-left at (x0,y0). yPlane/uvPlane are the locked NV12
	// planes; uvPlane = yPlane + pitch*height (contiguous NV12).
	void DrawDigitsNv12(BYTE* yPlane, BYTE* uvPlane, LONG pitch, UINT32 w, UINT32 h,
	                    const char* text, int x0, int y0, int scale)
	{
		const int cols = 5, rows = 7, sp = 1;
		int len = 0; for (const char* c = text; *c; ++c) ++len;
		const int boxW = len * (cols + sp) * scale + 2 * scale;
		const int boxH = rows * scale + 2 * scale;

		// Background box: Y = 16 (near-black), UV = 128 (neutral) so it's pure grayscale.
		for (int yy = 0; yy < boxH; ++yy)
		{
			int py = y0 + yy; if (py < 0 || py >= (int)h) continue;
			for (int xx = 0; xx < boxW; ++xx)
			{
				int px = x0 + xx; if (px < 0 || px >= (int)w) continue;
				yPlane[(LONG)py * pitch + px] = 16;
			}
		}
		for (int yy = 0; yy < boxH; yy += 2)
		{
			int py = y0 + yy; if (py < 0 || py >= (int)h) continue;
			int uvRow = py / 2;
			for (int xx = 0; xx < boxW; xx += 2)
			{
				int px = x0 + xx; if (px < 0 || px >= (int)w) continue;
				int uvx = (px / 2) * 2;
				uvPlane[(LONG)uvRow * pitch + uvx] = 128;
				uvPlane[(LONG)uvRow * pitch + uvx + 1] = 128;
			}
		}

		// Glyphs: Y = 235 (white).
		int cx = x0 + scale;
		for (const char* c = text; *c; ++c)
		{
			if (*c >= '0' && *c <= '9')
			{
				const uint8_t* g = kDigitFont[*c - '0'];
				for (int r = 0; r < rows; ++r)
				{
					uint8_t bits = g[r];
					for (int col = 0; col < cols; ++col)
					{
						if (!(bits & (1 << (cols - 1 - col)))) continue;
						for (int sy = 0; sy < scale; ++sy)
							for (int sx = 0; sx < scale; ++sx)
							{
								int px = cx + col * scale + sx;
								int py = y0 + scale + r * scale + sy;
								if (px >= 0 && px < (int)w && py >= 0 && py < (int)h)
									yPlane[(LONG)py * pitch + px] = 235;
							}
					}
				}
			}
			cx += (cols + sp) * scale;
		}
	}
}

// Burns the delivery counter into a real NV12 frame whose planes the caller already
// holds locked (CopyNv12ToSample). The synthetic FrameGenerator path draws its own
// counter with Direct2D, so this only needs to handle the shared-memory frames.
void MediaStream::DrawOverlayCounter(BYTE* yPlane, BYTE* uvPlane, LONG pitch, UINT64 value)
{
	if (!yPlane || !uvPlane) return;

	char text[32];
	snprintf(text, sizeof(text), "%llu", (unsigned long long)value);
	const int scale = max(2u, _videoHeight / 90); // ~ readable regardless of resolution
	DrawDigitsNv12(yPlane, uvPlane, pitch, _videoWidth, _videoHeight, text, 16, 16, scale);
}

// Pull the latest NV12 frame the app (FFmpeg) published into the frame shared
// memory (FrameChannelReader) and copy it into targetSample. S_FALSE when there is
// no fresh frame yet (producer not started, heartbeat stale, or geometry mismatch),
// so RequestSample falls back to the synthetic frame.
HRESULT MediaStream::CopyFrameChannelFrame(IMFSample* targetSample, DeliveryInfo& delivery)
{
	RETURN_HR_IF_NULL(E_POINTER, targetSample);

	auto& reader = FrameChannelReader::Instance();
	const uint8_t* slot = nullptr;
	uint32_t w = 0, h = 0, st = 0;
	uint64_t fseq = 0, fwritten = 0, hb = 0;
	_ffmpegFresh = false;

	// Acquires the latest slot; S_FALSE if there is none usable (not published, stale
	// heartbeat, or geometry mismatch).
	auto acquire = [&]() -> HRESULT {
		if (!reader.AcquireLatest(&slot, &w, &h, &st, &fseq, &fwritten, &hb) || !slot)
			return S_FALSE;
		delivery.acquired = TraceQpc();
		// Freshness: the producer stamps GetTickCount64() (system-wide, comparable across
		// processes) on every write; treat >2s without an update as "producer gone".
		const ULONGLONG now = GetTickCount64();
		const bool fresh = (hb != 0) && (now >= hb) && (now - hb <= 2000);
		_frameChannelRxFrames = fwritten;
		if (!fresh || w != _videoWidth || h != _videoHeight)
			return S_FALSE;
		return S_OK;
	};

	HRESULT hr = acquire();
	if (hr != S_OK)
		return hr;

	wil::com_ptr_nothrow<IMFMediaBuffer> dstBuffer;
	RETURN_IF_FAILED(targetSample->GetBufferByIndex(0, &dstBuffer));
	RETURN_IF_FAILED(CopyNv12ToSample(dstBuffer.get(), slot, (LONG)st, w, h, _overlayCounter));

	// A reset or ring wrap can invalidate the copy. Retry once, then use
	// the offline frame instead of delivering pixels from an old session.
	if (!reader.IsSlotStillValid(fseq))
	{
		if (acquire() != S_OK)
			return S_FALSE;
		RETURN_IF_FAILED(CopyNv12ToSample(dstBuffer.get(), slot, (LONG)st, w, h, _overlayCounter));
		if (!reader.IsSlotStillValid(fseq))
		{
			_tornFrameCount++;
			WINTRACE(L"MediaStream::CopyFrameChannelFrame - invalid copy discarded (frameSeq=%llu, total=%llu)",
				(unsigned long long)fseq, (unsigned long long)_tornFrameCount);
			return S_FALSE;
		}
	}

	_ffmpegFresh = true;
	delivery.seq = fseq;
	delivery.session = fseq - fwritten;
	return S_OK;
}

HRESULT MediaStream::Start(IMFMediaType* type)
{
	winrt::slim_lock_guard transition(_transitionLock);
	return StartTransition(type);
}

HRESULT MediaStream::StartTransition(IMFMediaType* type)
{
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue || !_allocator);
	RETURN_HR_IF_NULL(E_POINTER, type);
	if (_state == MF_STREAM_STATE_RUNNING)
		return S_OK;

	const bool resume = _state == MF_STREAM_STATE_PAUSED;
	if (!resume)
	{
		if (!_frameGenerator.HasD3DManager())
			RETURN_IF_FAILED(_frameGenerator.EnsureRenderTarget(_videoWidth, _videoHeight));

		if (!_deliveryTimer)
			_deliveryTimer = CreateThreadpoolTimer(&MediaStream::DeliveryTimerThunk, this, nullptr);
		RETURN_HR_IF_NULL(E_OUTOFMEMORY, _deliveryTimer);
		_frameReadyEvent = FrameChannelReader::Instance().FrameReadyEvent();
		if (_frameReadyEvent && !_frameWait)
			_frameWait = CreateThreadpoolWait(&MediaStream::FrameReadyWaitThunk, this, nullptr);

		constexpr DWORD kAllocatorSampleCount = 8;
		RETURN_IF_FAILED(_allocator->InitializeSampleAllocator(kAllocatorSampleCount, type));
		_currentType = type;
	}

	// Requests and callbacks cannot enter until the start event is queued and
	// both delivery paths are armed. Keep pending tokens across a pause.
	const DWORD periodMs = max(1u, (1000u * _hintFpsDen) / max(1u, _hintFpsNum));
	_deliveryPeriodMs = periodMs;
	_lastFrameEventTick = 0;
	_waitingSince = _consumerWait = 0;
	_frameDue = true;
	_frameWaitEnabled = _frameReadyEvent && _frameWait;
	_state = MF_STREAM_STATE_RUNNING;
	HRESULT hr = _queue->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, nullptr);
	if (FAILED(hr))
	{
		_frameWaitEnabled = false;
		_frameDue = false;
		_state = resume ? MF_STREAM_STATE_PAUSED : MF_STREAM_STATE_STOPPED;
		if (!resume)
			LOG_IF_FAILED(_allocator->UninitializeSampleAllocator());
		return hr;
	}

	LARGE_INTEGER rel; rel.QuadPart = -(LONGLONG)periodMs * 10000LL;
	FILETIME due{ rel.LowPart, (DWORD)rel.HighPart };
	SetThreadpoolTimer(_deliveryTimer, &due, periodMs, 0);
	if (_frameWaitEnabled)
		SetThreadpoolWait(_frameWait, _frameReadyEvent, nullptr);
	WINTRACE(L"MediaStream::Start - delivery: %s (fallback timer %u ms)",
		_frameWaitEnabled ? L"frame-ready event" : L"timer only", periodMs);
	DispatchSamples();
	return S_OK;
}

HRESULT MediaStream::Stop()
{
	winrt::slim_lock_guard transition(_transitionLock);
	return StopTransition();
}

HRESULT MediaStream::StopTransition()
{
	{
		winrt::slim_lock_guard lock(_lock);
		RETURN_HR_IF(MF_E_SHUTDOWN, !_queue || !_allocator);
		if (_state == MF_STREAM_STATE_STOPPED)
			return S_OK;
		_state = MF_STREAM_STATE_STOPPED;
		_frameWaitEnabled = false;
		_frameDue = false;
		_requests.clear();
	}

	// Never hold the delivery lock while waiting for callbacks.
	if (_frameWait)
	{
		SetThreadpoolWait(_frameWait, nullptr, nullptr);
		WaitForThreadpoolWaitCallbacks(_frameWait, TRUE);
	}
	if (_deliveryTimer)
	{
		SetThreadpoolTimer(_deliveryTimer, nullptr, 0, 0);
		WaitForThreadpoolTimerCallbacks(_deliveryTimer, TRUE);
	}

	RETURN_IF_FAILED(_allocator->UninitializeSampleAllocator());
	return _queue->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
}

MFSampleAllocatorUsage MediaStream::GetAllocatorUsage()
{
	return MFSampleAllocatorUsage_UsesProvidedAllocator;
}

HRESULT MediaStream::SetAllocator(IUnknown* allocator)
{
	RETURN_HR_IF_NULL(E_POINTER, allocator);
	winrt::slim_lock_guard transition(_transitionLock);
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue);
	RETURN_HR_IF(MF_E_INVALID_STATE_TRANSITION, _state != MF_STREAM_STATE_STOPPED);
	wil::com_ptr_nothrow<IMFVideoSampleAllocatorEx> next;
	RETURN_IF_FAILED(allocator->QueryInterface(&next));
	_allocator = std::move(next);
	return S_OK;
}

HRESULT MediaStream::SetD3DManager(IUnknown* manager)
{
	WINTRACE(L"MediaStream::SetD3DManager manager:%p", manager);
	RETURN_HR_IF_NULL(E_POINTER, manager);

	// The Frame Server hands us its D3D11 device manager for the output sample
	// allocator (it may allocate the consumer's samples as GPU textures). We no
	// longer keep it for a source-side GPU copy — frames now arrive as system-memory
	// NV12 from the app producer, so the copy is always CPU.
	winrt::slim_lock_guard transition(_transitionLock);
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue);
	RETURN_HR_IF_NULL(MF_E_NOT_INITIALIZED, _allocator.get());
	RETURN_IF_FAILED(_allocator->SetDirectXManager(manager));
	return _frameGenerator.SetD3DManager(manager, _videoWidth, _videoHeight);
}

HRESULT MediaStream::SetVideoConfig(UINT32 width, UINT32 height, UINT32 fpsNum, UINT32 fpsDen, GUID format)
{
	if (width > 0) _videoWidth = width;
	if (height > 0) _videoHeight = height;
	if (fpsNum > 0) _hintFpsNum = fpsNum;
	if (fpsDen > 0) _hintFpsDen = fpsDen;
	if (format != GUID_NULL) _format = format;
	WINTRACE(L"MediaStream::SetVideoConfig - %ux%u @%u/%u format=%s",
		_videoWidth, _videoHeight, _hintFpsNum, _hintFpsDen,
		GUID_ToStringW(_format).c_str());
	return BuildDescriptor();
}

HRESULT MediaStream::SetRuntimeContext(const StreamRuntimeContext& context)
{
	_generation = context.config.generation;
	_overlayEnabled = context.config.overlay != 0;
	{
		// Under _lock: the delivery path (Generate) reads it.
		winrt::slim_lock_guard lock(_lock);
		_frameGenerator.SetOfflineImagePath(context.config.offlineImagePath);
	}
	return SetVideoConfig(
		context.config.width,
		context.config.height,
		context.config.fpsNum,
		context.config.fpsDen,
		context.config.format);
}

void MediaStream::Shutdown()
{
	winrt::slim_lock_guard transition(_transitionLock);
	// Detach under the delivery lock. Pending callbacks see no queue and cannot re-arm.
	wil::com_ptr_nothrow<IMFMediaEventQueue> queue;
	{
		winrt::slim_lock_guard lock(_lock);
		_frameWaitEnabled = false;
		_state = MF_STREAM_STATE_STOPPED;
		queue = std::move(_queue);
	}
	if (queue)
		LOG_IF_FAILED_MSG(queue->Shutdown(), "Queue shutdown failed");

	// Drain callbacks outside the lock they acquire.
	if (_frameWait)
	{
		SetThreadpoolWait(_frameWait, nullptr, nullptr);
		WaitForThreadpoolWaitCallbacks(_frameWait, TRUE);
		CloseThreadpoolWait(_frameWait);
		_frameWait = nullptr;
	}
	if (_deliveryTimer)
	{
		SetThreadpoolTimer(_deliveryTimer, nullptr, 0, 0);
		WaitForThreadpoolTimerCallbacks(_deliveryTimer, TRUE);
		CloseThreadpoolTimer(_deliveryTimer);
		_deliveryTimer = nullptr;
	}

	{
		winrt::slim_lock_guard lock(_lock);
		_requests.clear();
		_frameDue = false;
		_descriptor.reset();
		_source.reset();
		_attributes.reset();
	}
}

// IMFMediaEventGenerator
STDMETHODIMP MediaStream::BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState)
{
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue);

	RETURN_IF_FAILED(_queue->BeginGetEvent(pCallback, punkState));
	return S_OK;
}

STDMETHODIMP MediaStream::EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent)
{
	RETURN_HR_IF_NULL(E_POINTER, ppEvent);
	*ppEvent = nullptr;
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue);

	RETURN_IF_FAILED(_queue->EndGetEvent(pResult, ppEvent));
	return S_OK;
}

STDMETHODIMP MediaStream::GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent)
{
	WINTRACE(L"MediaStream::GetEvent");
	RETURN_HR_IF_NULL(E_POINTER, ppEvent);
	*ppEvent = nullptr;
	// Release the lock before waiting so QueueEvent and Shutdown can wake us.
	wil::com_ptr_nothrow<IMFMediaEventQueue> queue;
	{
		winrt::slim_lock_guard lock(_lock);
		RETURN_HR_IF(MF_E_SHUTDOWN, !_queue);
		queue = _queue;
	}
	return queue->GetEvent(dwFlags, ppEvent);
}

STDMETHODIMP MediaStream::QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus, const PROPVARIANT* pvValue)
{
	WINTRACE(L"MediaStream::QueueEvent");
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue);

	RETURN_IF_FAILED(_queue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue));
	return S_OK;
}

// IMFMediaStream
STDMETHODIMP MediaStream::GetMediaSource(IMFMediaSource** ppMediaSource)
{
	WINTRACE(L"MediaStream::GetMediaSource");
	RETURN_HR_IF_NULL(E_POINTER, ppMediaSource);
	*ppMediaSource = nullptr;
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue || !_source);

	RETURN_IF_FAILED(_source.copy_to(ppMediaSource));
	return S_OK;
}

STDMETHODIMP MediaStream::GetStreamDescriptor(IMFStreamDescriptor** ppStreamDescriptor)
{
	WINTRACE(L"MediaStream::GetStreamDescriptor");
	RETURN_HR_IF_NULL(E_POINTER, ppStreamDescriptor);
	*ppStreamDescriptor = nullptr;
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue || !_descriptor);

	RETURN_IF_FAILED(_descriptor.copy_to(ppStreamDescriptor));
	return S_OK;
}

// IMFMediaStream::RequestSample — the Frame Server's "give me a frame" call. Per the MS
// custom-media-source model we do NOT produce or block here: the token is queued and we
// return immediately, so a work-queue thread is never held (deadlock-safe). Actual
// delivery is paced by the producer's frame-ready event, with a threadpool timer as
// fallback (see DispatchSamples/OnFrameReady/OnDeliveryTick), which
// is what stops the fast NV12 copy path from free-running to hundreds of samples/sec.
STDMETHODIMP MediaStream::RequestSample(IUnknown* pToken)
{
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_allocator || !_queue);

	RETURN_HR_IF(MF_E_INVALIDREQUEST, _state == MF_STREAM_STATE_STOPPED);

	// Construction from the raw pointer AddRefs (and stores null when pToken is null).
	_requests.emplace_back(pToken);
	if (_waitingSince)
	{
		_consumerWait = TraceQpc() - _waitingSince;
		_waitingSince = 0;
	}

	// Paused requests stay queued until resume. Stop cancels outstanding requests.
	DispatchSamples();
	return S_OK;
}

// Drains as many (frame-due AND pending-request) pairs as available, producing exactly one
// sample per due credit. _frameDue is a single-credit bool, so ticks that fire while no
// request is outstanding don't accumulate into a later burst. Runs under _lock (called
// from RequestSample and OnDeliveryTick, both already holding it).
void MediaStream::DispatchSamples()
{
	// Time with a due credit but no consumer request. Allocator retries
	// retain the request and do not extend this interval.
	if (_state == MF_STREAM_STATE_RUNNING && _frameDue && _requests.empty() && !_waitingSince)
		_waitingSince = TraceQpc();
	while (_state == MF_STREAM_STATE_RUNNING && _frameDue && !_requests.empty())
	{
		IUnknown* token = _requests.front().get();
		HRESULT hr = ProduceAndQueue(token);
		if (hr == MF_E_SAMPLEALLOCATOR_EMPTY)
		{
			// All output samples are still in flight downstream. Keep the request and
			// the due credit; retry on the next tick.
			WINTRACE(L"MediaStream::DispatchSamples - allocator empty, retrying next tick");
			break;
		}
		if (FAILED(hr))
		{
			// Fatal (allocation, token or event queue): the request can't be completed.
			// Surface it as MEError so the Frame Server tears down/reopens cleanly instead
			// of waiting forever on a token that will never come back.
			WINTRACE(L"MediaStream::DispatchSamples - ProduceAndQueue failed: 0x%08X, queueing MEError", hr);
			HRESULT hrEvt = _queue->QueueEventParamVar(MEError, GUID_NULL, hr, nullptr);
			if (FAILED(hrEvt))
				WINTRACE(L"MediaStream::DispatchSamples - MEError not queued: 0x%08X", hrEvt);
		}
		// Delivered (or failed and reported): consume the request and the credit.
		_requests.pop_front();
		_consumerWait = 0;
		_frameDue = false;
	}
}

// Allocates one output sample, fills it (FFmpeg frame-channel copy, else synthetic
// fallback), applies the diagnostic overlay, publishes stats, and queues the
// MEMediaSample event that completes one request. Runs under _lock.
HRESULT MediaStream::ProduceAndQueue(IUnknown* pToken)
{
	wil::com_ptr_nothrow<IMFSample> sample;
	HRESULT hr = _allocator->AllocateSample(&sample);
	if (hr == MF_E_SAMPLEALLOCATOR_EMPTY)
		return hr; // handled by the caller (retry next tick)
	RETURN_IF_FAILED(hr);

	// From here on, only attaching the token and queueing the event are fatal: a failed
	// fill still delivers the sample (synthetic, or whatever the buffer holds), because
	// every dropped request permanently shrinks the Frame Server's in-flight window.
	hr = sample->SetSampleTime(MFGetSystemTime());
	if (SUCCEEDED(hr))
		hr = sample->SetSampleDuration((10000000LL * _hintFpsDen) / max(1u, _hintFpsNum));
	if (FAILED(hr))
		WINTRACE(L"MediaStream::ProduceAndQueue - sample time/duration failed: 0x%08X", hr);

	wil::com_ptr_nothrow<IMFSample> outSample;

	DeliveryInfo delivery{};
	// The frame comes from the app (FFmpeg) via shared memory; the copy is always
	// CPU (system-memory NV12 slot). CopyFrameChannelFrame returns S_OK only when a
	// fresh frame is available — otherwise we fall through to the synthetic frame.
	{
		LARGE_INTEGER freq{}, t0{}, t1{};
		QueryPerformanceFrequency(&freq);
		QueryPerformanceCounter(&t0);
		HRESULT hrCopy = CopyFrameChannelFrame(sample.get(), delivery);
		QueryPerformanceCounter(&t1);
		if (hrCopy == S_OK)
		{
			outSample = sample;
			_lastCopyMs = freq.QuadPart > 0
				? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart
				: 0.0;
			// (The overlay counter, if enabled, was drawn inside the copy's lock.)
		}
		else if (FAILED(hrCopy))
		{
			WINTRACE(L"MediaStream::ProduceAndQueue - frame channel copy failed: 0x%08X, synthetic frame", hrCopy);
		}
	}

	if (!outSample)
	{
		// Reachable before the first frame ever arrives or when the producer's
		// heartbeat is stale (app closed / not decoding yet). Show the synthetic frame
		// so a disconnected camera doesn't look like a silent stall. The synthetic path
		// draws the overlay counter itself (Direct2D).
		RETURN_IF_FAILED(_frameGenerator.Generate(sample.get(), _format, &outSample, _overlayEnabled, _overlayCounter));
		RETURN_HR_IF_NULL(E_UNEXPECTED, outSample.get());
	}

	if (pToken)
	{
		RETURN_IF_FAILED(outSample->SetUnknown(MFSampleExtension_Token, pToken));
	}
	RETURN_IF_FAILED(_queue->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, outSample.get()));
	const auto queued = TraceQpc();
	const bool duplicate = _ffmpegFresh && _hasDeliveredFrame && delivery.seq == _lastDeliveredFrameSeq;
	if (_ffmpegFresh)
	{
		_renderedFrameCount++;
		if (duplicate) _declinedFrameCount++;
		_lastDeliveredFrameSeq = delivery.seq;
		_hasDeliveredFrame = true;
	}
	if (_overlayEnabled)
		_overlayCounter++;
	WINTRACE(L"RTVCAM delivery session=%llu seq=%llu acquired=%lld queued=%lld wait=%lld kind=%ls",
		delivery.session, delivery.seq, _ffmpegFresh ? delivery.acquired : 0LL, queued, _consumerWait,
		!_ffmpegFresh ? L"synthetic" : duplicate ? L"duplicate" : L"fresh");
	PublishStats();
	return S_OK;
}

// Periodic threadpool-timer callback, now only the FALLBACK pacer: makes one frame due
// only if no frame-ready event arrived for ~1.5 frame intervals (producer stopped/stale
// → synthetic frame at the nominal rate, or no event available at all → the old fixed
// cadence). Takes _lock (like RequestSample), so Stop()/Shutdown() must NOT hold _lock
// while draining callbacks — they don't.
void MediaStream::OnDeliveryTick()
{
	winrt::slim_lock_guard lock(_lock);
	if (_state != MF_STREAM_STATE_RUNNING || !_queue)
		return;
	const ULONGLONG now = GetTickCount64();
	const bool eventsFlowing = _frameWaitEnabled && _lastFrameEventTick != 0 &&
		now - _lastFrameEventTick <= (ULONGLONG)_deliveryPeriodMs * 3 / 2;
	if (eventsFlowing)
		return;
	_frameDue = true;
	DispatchSamples();
}

void CALLBACK MediaStream::DeliveryTimerThunk(PTP_CALLBACK_INSTANCE, void* ctx, PTP_TIMER)
{
	static_cast<MediaStream*>(ctx)->OnDeliveryTick();
}

// Frame-ready wait callback: the producer just published a new frame, so make one frame
// due and deliver it if a request is waiting (single credit — a burst of frames still
// yields at most one sample per request). A threadpool wait fires once per arming, so
// re-arm here, but only while enabled (Stop()/Shutdown() clear it under _lock before
// disarming, so no re-armed wait outlives them). Takes _lock, like OnDeliveryTick.
void MediaStream::OnFrameReady(PTP_WAIT wait)
{
	winrt::slim_lock_guard lock(_lock);
	if (!_frameWaitEnabled || _state != MF_STREAM_STATE_RUNNING || !_queue)
		return;
	_lastFrameEventTick = GetTickCount64();
	_frameDue = true;
	DispatchSamples();
	SetThreadpoolWait(wait, _frameReadyEvent, nullptr);
}

void CALLBACK MediaStream::FrameReadyWaitThunk(PTP_CALLBACK_INSTANCE, void* ctx, PTP_WAIT wait, TP_WAIT_RESULT)
{
	static_cast<MediaStream*>(ctx)->OnFrameReady(wait);
}

// Assembles the current snapshot (whatever RequestSample just did) and hands it
// to StatsPublisher. Runs every RequestSample tick (~30x/sec, the Frame
// Server's natural cadence) so the app-side UI always has fresh numbers without
// needing a dedicated timer thread here.
void MediaStream::PublishStats()
{
	VCamFrameServerStats snapshot{};

	// The app (FFmpeg) is the producer: derive state from whether its heartbeat is
	// fresh, and rx from the producer's own frame counter. The Frame Server's own
	// copy is always CPU (system-memory NV12 slot), so the hw-accel flags — which
	// tracked the old in-process GPU zero-copy path — are always 0 here; the real
	// decode-on-GPU signal lives app-side (VCam_IsFfmpegProducerHardware).
	snapshot.sessionState = static_cast<uint32_t>(
		_ffmpegFresh ? VCamSessionStateWire::Running : VCamSessionStateWire::Starting);
	snapshot.rxFrames = _frameChannelRxFrames;
	snapshot.droppedFrames = 0;
	snapshot.renderedFrames = _renderedFrameCount;
	snapshot.declinedFrames = _declinedFrameCount;
	snapshot.driftMs = 0.0; // pacing/latency is managed app-side by the FFmpeg producer
	snapshot.lastCopyMs = _lastCopyMs;
	snapshot.width = _videoWidth;
	snapshot.height = _videoHeight;
	snapshot.fpsNum = _hintFpsNum;
	snapshot.fpsDen = _hintFpsDen;
	snapshot.hwAccelCapable = 0u;
	snapshot.hwAccelActive = 0u;

	StatsPublisher::Instance().Publish(snapshot);
}

// IMFMediaStream2
STDMETHODIMP MediaStream::SetStreamState(MF_STREAM_STATE value)
{
	winrt::slim_lock_guard transition(_transitionLock);
	{
		winrt::slim_lock_guard lock(_lock);
		RETURN_HR_IF(MF_E_SHUTDOWN, !_queue);
		if (_state == value)
			return S_OK;
		if (value == MF_STREAM_STATE_PAUSED)
		{
			RETURN_HR_IF(MF_E_INVALID_STATE_TRANSITION, _state != MF_STREAM_STATE_RUNNING);
			_state = value;
			_frameDue = false;
			_frameWaitEnabled = false;
			SetThreadpoolTimer(_deliveryTimer, nullptr, 0, 0);
			if (_frameWait)
				SetThreadpoolWait(_frameWait, nullptr, nullptr);
		}
	}
	switch (value)
	{
	case MF_STREAM_STATE_PAUSED:
		if (_frameWait)
			WaitForThreadpoolWaitCallbacks(_frameWait, TRUE);
		WaitForThreadpoolTimerCallbacks(_deliveryTimer, TRUE);
		return S_OK;
	case MF_STREAM_STATE_RUNNING:
		return StartTransition(_currentType.get());
	case MF_STREAM_STATE_STOPPED:
		return StopTransition();
	default:
		return MF_E_INVALID_STATE_TRANSITION;
	}
}

STDMETHODIMP MediaStream::GetStreamState(MF_STREAM_STATE* value)
{
	winrt::slim_lock_guard lock(_lock);
	RETURN_HR_IF(MF_E_SHUTDOWN, !_queue);
	WINTRACE(L"MediaStream::GetStreamState state:%u", _state);
	RETURN_HR_IF_NULL(E_POINTER, value);
	*value = _state;
	return S_OK;
}

// IKsControl
STDMETHODIMP_(NTSTATUS) MediaStream::KsProperty(PKSPROPERTY property, ULONG length, LPVOID data, ULONG dataLength, ULONG* bytesReturned)
{
	WINTRACE(L"MediaStream::KsProperty len:%u data:%p dataLength:%u", length, data, dataLength);
	RETURN_HR_IF_NULL(E_POINTER, property);
	RETURN_HR_IF_NULL(E_POINTER, bytesReturned);
	winrt::slim_lock_guard lock(_lock);

	WINTRACE(L"MediaStream::KsProperty prop:%s", PKSIDENTIFIER_ToString(property, length).c_str());

	return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP_(NTSTATUS) MediaStream::KsMethod(PKSMETHOD method, ULONG length, LPVOID data, ULONG dataLength, ULONG* bytesReturned)
{
	WINTRACE(L"MediaStream::KsMethod len:%u data:%p dataLength:%u", length, data, dataLength);
	RETURN_HR_IF_NULL(E_POINTER, method);
	RETURN_HR_IF_NULL(E_POINTER, bytesReturned);
	winrt::slim_lock_guard lock(_lock);

	WINTRACE(L"MediaStream::KsMethod method:%s", PKSIDENTIFIER_ToString(method, length).c_str());

	return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP_(NTSTATUS) MediaStream::KsEvent(PKSEVENT evt, ULONG length, LPVOID data, ULONG dataLength, ULONG* bytesReturned)
{
	WINTRACE(L"MediaStream::KsEvent evt:%p len:%u data:%p dataLength:%u", evt, length, data, dataLength);
	RETURN_HR_IF_NULL(E_POINTER, bytesReturned);
	winrt::slim_lock_guard lock(_lock);

	WINTRACE(L"MediaStream::KsEvent event:%s", PKSIDENTIFIER_ToString(evt, length).c_str());
	return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}
