#include "Nv12PanelRenderer.h"
#include <cstring> // memcpy

extern "C" {
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

Nv12PanelRenderer::~Nv12PanelRenderer()
{
	Stop();
}

void Nv12PanelRenderer::Start()
{
	if (_running.load())
		return;

	LARGE_INTEGER freq{};
	QueryPerformanceFrequency(&freq);
	_qpcFreq = freq.QuadPart;
	_lastAcceptQpc.store(0);
	_rendered.store(0);
	_lastRenderMs.store(0.0);

	{
		std::lock_guard<std::mutex> lk(_frameMutex);
		_renderStop = false;
		_frameDirty = false;
	}
	_renderThread = std::thread(&Nv12PanelRenderer::RenderLoop, this);
	_running.store(true);
}

void Nv12PanelRenderer::Stop()
{
	_running.store(false);

	// The render thread may be blocked waiting for a frame.
	{
		std::lock_guard<std::mutex> lk(_frameMutex);
		_renderStop = true;
	}
	_frameCv.notify_all();
	if (_renderThread.joinable())
		_renderThread.join();

	// Safe to release renderer resources now: the only thread touching them is joined.
	ReleaseBackBuffer();
	if (_swsBgra)
	{
		sws_freeContext(_swsBgra);
		_swsBgra = nullptr;
	}
}

// Visible on screen as far as we can tell cheaply: the panel and its parents are
// WS_VISIBLE and the top-level form is not minimized (a minimized window keeps
// WS_VISIBLE, hence the explicit IsIconic). None of these send messages to the UI
// thread, so they are safe from the producing/render threads.
bool Nv12PanelRenderer::IsWindowShown(HWND hwnd) const
{
	if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd))
		return false;
	HWND root = GetAncestor(hwnd, GA_ROOT);
	return !(root && IsIconic(root));
}

bool Nv12PanelRenderer::WantsFrame(bool* throttled)
{
	if (throttled) *throttled = false;
	if (!_running.load() || !IsWindowShown(_hwnd.load()))
		return false;

	const uint64_t intervalUs = _minIntervalUs.load();
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	const int64_t freq = _qpcFreq.load();
	if (intervalUs != 0 && freq > 0)
	{
		const int64_t last = _lastAcceptQpc.load();
		const uint64_t elapsedUs = (uint64_t)((now.QuadPart - last) * 1000000 / freq);
		// A quarter-interval of slack, so source frames arriving with jitter right at
		// the boundary are not skipped (which would halve the shown rate).
		if (last != 0 && elapsedUs + intervalUs / 4 < intervalUs)
		{
			if (throttled) *throttled = true;
			return false;
		}
	}
	_lastAcceptQpc.store(now.QuadPart);
	return true;
}

// Producing thread: pack the frame tightly (stride == width) into the staging
// buffer and wake the render thread. Cheap — a couple of memcpys, no convert/blit —
// so the producer is never throttled by rendering.
void Nv12PanelRenderer::Submit(const uint8_t* y, int strideY, const uint8_t* uv, int strideUV,
                               uint32_t w, uint32_t h)
{
	if (w == 0 || h == 0 || !y || !uv)
		return;

	const size_t ySize = (size_t)w * h;
	const size_t uvSize = (size_t)w * (h / 2); // NV12: h/2 rows of w interleaved UV bytes

	{
		std::lock_guard<std::mutex> lk(_frameMutex);
		_stagingNv12.resize(ySize + uvSize);
		uint8_t* dstY = _stagingNv12.data();
		uint8_t* dstUV = dstY + ySize;
		// Drop the source's alignment padding: destination stride == width.
		for (uint32_t r = 0; r < h; ++r)
			memcpy(dstY + (size_t)r * w, y + (size_t)r * strideY, w);
		for (uint32_t r = 0; r < h / 2; ++r)
			memcpy(dstUV + (size_t)r * w, uv + (size_t)r * strideUV, w);
		_stgW = w;
		_stgH = h;
		_frameDirty = true;
	}
	_frameCv.notify_one();
}

void Nv12PanelRenderer::ReleaseBackBuffer()
{
	if (_memDC)
	{
		if (_oldBmp)
			SelectObject(_memDC, _oldBmp);
		DeleteDC(_memDC);
		_memDC = nullptr;
	}
	if (_memBmp)
	{
		DeleteObject(_memBmp);
		_memBmp = nullptr;
	}
	_oldBmp = nullptr;
	_bbW = 0;
	_bbH = 0;
}

// Render thread: wait for a staged frame, convert NV12 -> BGRA at the size it is
// drawn in the panel (letterboxed), and blit it (double-buffered). Converting at the
// drawn size rather than the source size makes a 1080p/4K frame shown in a small
// panel cost a fraction of a full-size conversion, and the blit is 1:1.
void Nv12PanelRenderer::RenderLoop()
{
	LARGE_INTEGER freq{};
	QueryPerformanceFrequency(&freq);

	for (;;)
	{
		uint32_t w = 0, h = 0;
		{
			std::unique_lock<std::mutex> lk(_frameMutex);
			_frameCv.wait(lk, [this] { return _frameDirty || _renderStop; });
			if (_renderStop)
				break;
			_renderNv12.swap(_stagingNv12); // O(1): take the latest staged frame
			w = _stgW;
			h = _stgH;
			_frameDirty = false;
		}
		if (w == 0 || h == 0 ||
			_renderNv12.size() < (size_t)w * h + (size_t)w * (h / 2))
			continue;

		HWND hwnd = _hwnd.load();
		if (!IsWindowShown(hwnd))
			continue;

		RECT rc{};
		GetClientRect(hwnd, &rc);
		const int cw = rc.right - rc.left;
		const int ch = rc.bottom - rc.top;
		if (cw <= 0 || ch <= 0)
			continue;

		// Fit the frame into the panel preserving its aspect ratio.
		const double scale = min((double)cw / (double)w, (double)ch / (double)h);
		const int dw = (int)(w * scale);
		const int dh = (int)(h * scale);
		if (dw <= 0 || dh <= 0)
			continue;
		const int dx = (cw - dw) / 2;
		const int dy = (ch - dh) / 2;

		LARGE_INTEGER t0{}, t1{};
		QueryPerformanceCounter(&t0);

		// NV12 (tight, stride == width) -> BGRA at the drawn size.
		_swsBgra = sws_getCachedContext(_swsBgra,
			(int)w, (int)h, AV_PIX_FMT_NV12,
			dw, dh, AV_PIX_FMT_BGRA,
			SWS_BILINEAR, nullptr, nullptr, nullptr);
		if (!_swsBgra)
			continue;

		const uint8_t* srcY = _renderNv12.data();
		const uint8_t* srcUV = srcY + (size_t)w * h;
		const int dstStride = dw * 4;
		_bgra.resize((size_t)dstStride * dh);

		const uint8_t* srcData[4] = { srcY, srcUV, nullptr, nullptr };
		int srcStride[4] = { (int)w, (int)w, 0, 0 };
		uint8_t* dstData[4] = { _bgra.data(), nullptr, nullptr, nullptr };
		int dstLines[4] = { dstStride, 0, 0, 0 };

		if (sws_scale(_swsBgra, srcData, srcStride, 0, (int)h, dstData, dstLines) != dh)
			continue;

		HDC winDC = GetDC(hwnd);
		if (!winDC)
			continue;

		// (Re)create the back buffer if the panel size changed.
		if (!_memDC || _bbW != cw || _bbH != ch)
		{
			ReleaseBackBuffer();
			_memDC = CreateCompatibleDC(winDC);
			if (_memDC)
			{
				_memBmp = CreateCompatibleBitmap(winDC, cw, ch);
				if (_memBmp)
				{
					_oldBmp = SelectObject(_memDC, _memBmp);
					_bbW = cw;
					_bbH = ch;
				}
				else
				{
					DeleteDC(_memDC);
					_memDC = nullptr;
				}
			}
		}

		if (_memDC && _memBmp)
		{
			// Black background (letterbox bars), then the frame 1:1 at its position.
			RECT full{ 0, 0, cw, ch };
			FillRect(_memDC, &full, (HBRUSH)GetStockObject(BLACK_BRUSH));

			BITMAPINFO bmi{};
			bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bmi.bmiHeader.biWidth = dw;
			bmi.bmiHeader.biHeight = -dh; // top-down
			bmi.bmiHeader.biPlanes = 1;
			bmi.bmiHeader.biBitCount = 32;
			bmi.bmiHeader.biCompression = BI_RGB;

			StretchDIBits(_memDC, dx, dy, dw, dh, 0, 0, dw, dh,
				_bgra.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);

			BitBlt(winDC, 0, 0, cw, ch, _memDC, 0, 0, SRCCOPY);
			_rendered.fetch_add(1);
		}

		ReleaseDC(hwnd, winDC);

		QueryPerformanceCounter(&t1);
		_lastRenderMs.store(freq.QuadPart > 0
			? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart
			: 0.0);
	}
}
