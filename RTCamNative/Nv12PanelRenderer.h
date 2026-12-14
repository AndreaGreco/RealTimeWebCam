#pragma once
#include <windows.h>
#include <cstdint>
#include <atomic>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>

// Forward declaration so this header stays free of libav includes (the NV12->BGRA
// scaler is a libswscale object, used only inside the .cpp / native TU).
struct SwsContext;

// Draws NV12 frames into a window (the WinForms video panel) on its own render
// thread. Shared by the preview player (every decoded frame) and by the virtual
// camera producer's live view (throttled, see SetMaxFps / WantsFrame).
//
// The producing thread only packs the frame into a staging buffer (Submit, a
// memcpy) and signals; the render thread converts NV12 -> BGRA straight at the
// size drawn in the panel (letterboxed, aspect kept) and blits it with a
// double-buffered GDI path (back buffer + one BitBlt, no flicker). Single-slot
// latest-wins: if rendering is slower than the producer, intermediate frames are
// simply overwritten. Nothing is converted or drawn while the window is hidden or
// its top-level window is minimized.
//
// Threading: Submit/WantsFrame from the producing thread, Start/Stop/SetWindow/
// SetMaxFps/stats from the UI thread. Stop() joins the render thread and releases
// the GDI objects and the scaler, so it must be called before the HWND is destroyed.
class Nv12PanelRenderer
{
public:
	Nv12PanelRenderer() = default;
	~Nv12PanelRenderer();
	Nv12PanelRenderer(const Nv12PanelRenderer&) = delete;
	Nv12PanelRenderer& operator=(const Nv12PanelRenderer&) = delete;

	void Start();
	void Stop();
	bool IsRunning() const { return _running.load(); }

	void SetWindow(HWND hwnd) { _hwnd.store(hwnd); }
	HWND Window() const { return _hwnd.load(); }

	// Upper bound on the frames accepted by WantsFrame (0 = no limit).
	void SetMaxFps(uint32_t fps) { _minIntervalUs.store(fps ? 1000000ull / fps : 0); }

	// Cheap check for a producer that wants to skip the staging copy when it would
	// not be drawn: false when not running, no/hidden window, minimized top-level
	// window, or a frame was accepted less than 1/maxFps ago. A true result counts as
	// accepting a frame (starts the next throttle interval), so call it once per frame.
	bool WantsFrame(bool* throttled = nullptr);

	// Packs the frame (NV12, any strides) into the staging buffer and wakes the
	// render thread.
	void Submit(const uint8_t* y, int strideY, const uint8_t* uv, int strideUV,
	            uint32_t w, uint32_t h);

	unsigned long long RenderedFrames() const { return _rendered.load(); }
	double LastRenderMs() const { return _lastRenderMs.load(); }

private:
	void RenderLoop();
	void ReleaseBackBuffer();
	bool IsWindowShown(HWND hwnd) const;

	std::atomic<HWND> _hwnd{ nullptr };
	std::atomic<bool> _running{ false };
	std::atomic<uint64_t> _minIntervalUs{ 0 };
	std::atomic<int64_t> _lastAcceptQpc{ 0 }; // producing thread only (atomic for Start's reset)
	std::atomic<int64_t> _qpcFreq{ 0 };

	// --- Producer -> render handoff -----------------------------------------
	// Submit packs the latest NV12 frame (tightly, stride == width) into _stagingNv12
	// under _frameMutex and sets _frameDirty; the render thread swaps it into
	// _renderNv12 and clears the flag.
	std::thread _renderThread;
	std::mutex _frameMutex;
	std::condition_variable _frameCv;
	bool _renderStop = false;              // guarded by _frameMutex
	std::vector<uint8_t> _stagingNv12;     // guarded by _frameMutex
	uint32_t _stgW = 0, _stgH = 0;         // guarded by _frameMutex
	bool _frameDirty = false;              // guarded by _frameMutex
	std::vector<uint8_t> _renderNv12;      // render thread only (swapped from staging)

	// --- Renderer state (render thread only) --------------------------------
	SwsContext* _swsBgra = nullptr; // NV12 -> BGRA scaler (cached)
	std::vector<uint8_t> _bgra;     // BGRA frame at the drawn size, dw*4 stride
	HDC _memDC = nullptr;           // back-buffer DC
	HBITMAP _memBmp = nullptr;      // back-buffer bitmap
	HGDIOBJ _oldBmp = nullptr;
	int _bbW = 0;                   // back-buffer size
	int _bbH = 0;

	// --- Stats (render thread writes, UI thread reads) -----------------------
	std::atomic<unsigned long long> _rendered{ 0 }; // frames actually blitted
	std::atomic<double> _lastRenderMs{ 0.0 };       // last convert+blit cost
};
