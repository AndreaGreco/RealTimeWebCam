#include "pch.h"
#include "Undocumented.h"
#include "Tools.h"
#include "EnumNames.h"
#include "MFTools.h"
#include "FrameGenerator.h"
#include <shlwapi.h>
#include <vector>

#pragma comment(lib, "shlwapi")

namespace
{
	// How often Generate() looks at the offline image file (one GetFileAttributesEx).
	constexpr ULONGLONG kOfflineImageCheckMs = 2000;
	// Refuse absurd files (the app writes a re-encoded PNG, normally well under this).
	constexpr ULONGLONG kOfflineImageMaxBytes = 64ull * 1024 * 1024;
}

void FrameGenerator::SetOfflineImagePath(const wchar_t* path)
{
	const std::wstring next(path ? path : L"");
	if (next == _offlineImagePath)
		return;

	WINTRACE(L"FrameGenerator offline image path '%s'", next.c_str());
	_offlineImagePath = next;
	_offlineImage.reset();
	_offlineImageWriteTime = {};
	_offlineImageSize = 0;
	_offlineImageNextCheck = 0;
}

// Looks at the offline image file at most every kOfflineImageCheckMs and (re)loads it
// when its timestamp/size changed; drops it when the file is gone. Failures just leave
// the default text frame — the synthetic frame must never fail because of the image.
void FrameGenerator::RefreshOfflineImage()
{
	const ULONGLONG now = GetTickCount64();
	if (now < _offlineImageNextCheck)
		return;
	_offlineImageNextCheck = now + kOfflineImageCheckMs;

	const std::wstring& path = _offlineImagePath;
	WIN32_FILE_ATTRIBUTE_DATA data{};
	if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
	{
		if (_offlineImage)
			WINTRACE(L"FrameGenerator offline image removed");
		_offlineImage.reset();
		_offlineImageWriteTime = {};
		_offlineImageSize = 0;
		return;
	}

	const ULONGLONG size = ((ULONGLONG)data.nFileSizeHigh << 32) | data.nFileSizeLow;
	if (size == _offlineImageSize && CompareFileTime(&data.ftLastWriteTime, &_offlineImageWriteTime) == 0)
		return; // unchanged (loaded, or already known to be unusable)

	_offlineImageWriteTime = data.ftLastWriteTime;
	_offlineImageSize = size;
	_offlineImage.reset();
	HRESULT hr = LoadOfflineImage(path);
	WINTRACE(L"FrameGenerator offline image load '%s' (%llu bytes): 0x%08X", path.c_str(), size, hr);
}

// Decodes the image into a D2D bitmap bound to _renderTarget. The file is read into
// memory first (with full sharing) so the app can replace it at any time without
// hitting a decoder that keeps it open.
HRESULT FrameGenerator::LoadOfflineImage(const std::wstring& path)
{
	RETURN_HR_IF_NULL(E_UNEXPECTED, _renderTarget.get());

	wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
	RETURN_LAST_ERROR_IF(!file);

	LARGE_INTEGER fileSize{};
	RETURN_IF_WIN32_BOOL_FALSE(GetFileSizeEx(file.get(), &fileSize));
	RETURN_HR_IF(E_INVALIDARG, fileSize.QuadPart <= 0 || (ULONGLONG)fileSize.QuadPart > kOfflineImageMaxBytes);

	std::vector<BYTE> bytes((size_t)fileSize.QuadPart);
	DWORD read = 0;
	RETURN_IF_WIN32_BOOL_FALSE(ReadFile(file.get(), bytes.data(), (DWORD)bytes.size(), &read, nullptr));
	RETURN_HR_IF(E_FAIL, read != bytes.size());
	file.reset();

	if (!_wicFactory)
		RETURN_IF_FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&_wicFactory)));

	wil::com_ptr_nothrow<IStream> stream;
	stream.attach(SHCreateMemStream(bytes.data(), (UINT)bytes.size()));
	RETURN_IF_NULL_ALLOC(stream.get());

	wil::com_ptr_nothrow<IWICBitmapDecoder> decoder;
	RETURN_IF_FAILED(_wicFactory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder));
	wil::com_ptr_nothrow<IWICBitmapFrameDecode> frame;
	RETURN_IF_FAILED(decoder->GetFrame(0, &frame));

	wil::com_ptr_nothrow<IWICFormatConverter> converter;
	RETURN_IF_FAILED(_wicFactory->CreateFormatConverter(&converter));
	RETURN_IF_FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA,
		WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut));

	RETURN_IF_FAILED(_renderTarget->CreateBitmapFromWicBitmap(converter.get(), nullptr, &_offlineImage));
	return S_OK;
}

HRESULT FrameGenerator::EnsureRenderTarget(UINT width, UINT height)
{
	if (!HasD3DManager() && (!_bitmap || !_renderTarget || _width != width || _height != height))
	{
		// create a D2D1 render target from WIC bitmap
		wil::com_ptr_nothrow<ID2D1Factory> d2d1Factory;
		RETURN_IF_FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, IID_PPV_ARGS(&d2d1Factory)));

		wil::com_ptr_nothrow<IWICImagingFactory> wicFactory;
		RETURN_IF_FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&wicFactory)));

		RETURN_IF_FAILED(wicFactory->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, &_bitmap));

		D2D1_RENDER_TARGET_PROPERTIES props{};
		props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
		props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
		RETURN_IF_FAILED(d2d1Factory->CreateWicBitmapRenderTarget(_bitmap.get(), props, &_renderTarget));

		RETURN_IF_FAILED(CreateRenderTargetResources(width, height));
	}

	_prevTime = MFGetSystemTime();
	_frame = 0;
	return S_OK;
}

bool FrameGenerator::HasD3DManager() const
{
	return _texture && _converter && _renderTarget;
}

HRESULT FrameGenerator::SetD3DManager(IUnknown* manager, UINT width, UINT height)
{
	RETURN_HR_IF_NULL(E_POINTER, manager);
	RETURN_HR_IF(E_INVALIDARG, !width || !height);

	// Publish only a fully configured target. Discard any previous device on failure.
	FrameGenerator next;
	HRESULT hr = next.InitializeGpu(manager, width, height);
	if (FAILED(hr))
	{
		WINTRACE(L"GPU fallback initialization failed: 0x%08X, using WIC", hr);
		next = FrameGenerator{};
		hr = next.EnsureRenderTarget(width, height);
	}
	if (FAILED(hr))
		next = FrameGenerator{};
	next._offlineImagePath = std::move(_offlineImagePath);
	*this = std::move(next);
	return hr;
}

HRESULT FrameGenerator::InitializeGpu(IUnknown* manager, UINT width, UINT height)
{
	wil::com_ptr_nothrow<IMFDXGIDeviceManager> dxgi;
	RETURN_IF_FAILED(manager->QueryInterface(&dxgi));
	HANDLE handle = nullptr;
	RETURN_IF_FAILED(dxgi->OpenDeviceHandle(&handle));
	wil::com_ptr_nothrow<ID3D11Device> device;
	HRESULT hr = dxgi->GetVideoService(handle, IID_PPV_ARGS(&device));
	LOG_IF_FAILED(dxgi->CloseDeviceHandle(handle));
	RETURN_IF_FAILED(hr);

	// create a texture/surface to write
	CD3D11_TEXTURE2D_DESC desc
	(
		DXGI_FORMAT_B8G8R8A8_UNORM,
		width,
		height,
		1,
		1,
		D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET
	);
	RETURN_IF_FAILED(device->CreateTexture2D(&desc, nullptr, &_texture));
	wil::com_ptr_nothrow<IDXGISurface> surface;
	RETURN_IF_FAILED(_texture.copy_to(&surface));

	// create a D2D1 render target from 2D GPU surface
	wil::com_ptr_nothrow<ID2D1Factory> d2d1Factory;
	RETURN_IF_FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, IID_PPV_ARGS(&d2d1Factory)));

	auto props = D2D1::RenderTargetProperties
	(
		D2D1_RENDER_TARGET_TYPE_DEFAULT,
		D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_PREMULTIPLIED)
	);
	RETURN_IF_FAILED(d2d1Factory->CreateDxgiSurfaceRenderTarget(surface.get(), props, &_renderTarget));

	RETURN_IF_FAILED(CreateRenderTargetResources(width, height));

	// create GPU RGB => NV12 converter
	RETURN_IF_FAILED(CoCreateInstance(CLSID_VideoProcessorMFT, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&_converter)));

	wil::com_ptr_nothrow<IMFAttributes> atts;
	RETURN_IF_FAILED(_converter->GetAttributes(&atts));
	TraceMFAttributes(atts.get(), L"VideoProcessorMFT");

	wil::com_ptr_nothrow<IMFMediaType> inputType;
	RETURN_IF_FAILED(MFCreateMediaType(&inputType));
	RETURN_IF_FAILED(inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	RETURN_IF_FAILED(inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32));
	RETURN_IF_FAILED(MFSetAttributeSize(inputType.get(), MF_MT_FRAME_SIZE, width, height));
	RETURN_IF_FAILED(_converter->SetInputType(0, inputType.get(), 0));

	wil::com_ptr_nothrow<IMFMediaType> outputType;
	RETURN_IF_FAILED(MFCreateMediaType(&outputType));
	RETURN_IF_FAILED(outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	RETURN_IF_FAILED(outputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
	RETURN_IF_FAILED(MFSetAttributeSize(outputType.get(), MF_MT_FRAME_SIZE, width, height));
	RETURN_IF_FAILED(_converter->SetOutputType(0, outputType.get(), 0));

	// make sure the video processor works on GPU
	RETURN_IF_FAILED(_converter->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)manager));

	MFT_OUTPUT_STREAM_INFO info{};
	RETURN_IF_FAILED(_converter->GetOutputStreamInfo(0, &info));
	WINTRACE(L"FrameGenerator::InitializeGpu CLSID_VideoProcessorMFT flags:0x%08X size:%u alignment:%u", info.dwFlags, info.cbSize, info.cbAlignment);

	// ProcessOutput below expects the MFT to supply its own sample.
	RETURN_HR_IF(E_UNEXPECTED, !(info.dwFlags &
		(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)));
	return S_OK;
}

// common to CPU & GPU
HRESULT FrameGenerator::CreateRenderTargetResources(UINT width, UINT height)
{
	assert(_renderTarget);
	RETURN_IF_FAILED(_renderTarget->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &_whiteBrush));

	RETURN_IF_FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&_dwrite));
	RETURN_IF_FAILED(_dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 40, L"", &_textFormat));
	RETURN_IF_FAILED(_textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER));
	RETURN_IF_FAILED(_textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER));
	_width = width;
	_height = height;

	// A D2D bitmap belongs to the render target that created it: force a reload on
	// the next Generate() for the new target.
	_offlineImage.reset();
	_offlineImageWriteTime = {};
	_offlineImageSize = 0;
	_offlineImageNextCheck = 0;
	return S_OK;
}

HRESULT FrameGenerator::Generate(IMFSample* sample, REFGUID format, IMFSample** outSample,
	bool drawCounter, UINT64 counter)
{
	RETURN_HR_IF_NULL(E_POINTER, sample);
	RETURN_HR_IF_NULL(E_POINTER, outSample);
	*outSample = nullptr;

	// Render the user's offline image (aspect-fit, letterboxed) or, without one,
	// "Camera IP non connessa" on a dark background (CPU and GPU paths share this step)
	RETURN_HR_IF(E_UNEXPECTED, !_renderTarget || !_textFormat || !_dwrite || !_whiteBrush);
	{
		RefreshOfflineImage();

		_renderTarget->BeginDraw();
		_renderTarget->Clear(D2D1::ColorF(0.08f, 0.08f, 0.08f, 1.0f));

		if (_offlineImage)
		{
			const D2D1_SIZE_F img = _offlineImage->GetSize();
			if (img.width > 0 && img.height > 0)
			{
				const float scale = min((float)_width / img.width, (float)_height / img.height);
				const float w = img.width * scale;
				const float h = img.height * scale;
				const float x = ((float)_width - w) / 2;
				const float y = ((float)_height - h) / 2;
				_renderTarget->DrawBitmap(_offlineImage.get(), D2D1::RectF(x, y, x + w, y + h),
					1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
			}
		}

		// With the diagnostic overlay on, append the delivery counter so the synthetic frame
		// advances at the same rate the real path is delivered. (The build date/time that
		// used to be baked in here was a redeploy check — not something end users should see.)
		// A custom image replaces the built-in text; only the counter is drawn over it.
		wchar_t text[128] = {};
		if (_offlineImage)
		{
			if (drawCounter)
				swprintf_s(text, L"frame: %llu", (unsigned long long)counter);
		}
		else if (drawCounter)
			swprintf_s(text, L"Camera IP non connessa\nframe: %llu", (unsigned long long)counter);
		else
			wcscpy_s(text, L"Camera IP non connessa");

		if (text[0])
		{
			wil::com_ptr_nothrow<IDWriteTextLayout> layout;
			HRESULT hr = _dwrite->CreateTextLayout(text, (UINT32)wcslen(text), _textFormat.get(), (FLOAT)_width, (FLOAT)_height, &layout);
			if (FAILED(hr))
			{
				_renderTarget->EndDraw();
				return hr;
			}
			_renderTarget->DrawTextLayout(D2D1::Point2F(0, 0), layout.get(), _whiteBrush.get());
		}
		RETURN_IF_FAILED(_renderTarget->EndDraw());
	}

	// build a sample using either D3D/DXGI (GPU) or WIC (CPU)
	wil::com_ptr_nothrow<IMFMediaBuffer> mediaBuffer;
	if (HasD3DManager())
	{
		// Keep the allocator's NV12 sample intact even if the MFT fails.
		wil::com_ptr_nothrow<IMFSample> input;
		RETURN_IF_FAILED(MFCreateSample(&input));
		LONGLONG time = 0, duration = 0;
		RETURN_IF_FAILED(sample->GetSampleTime(&time));
		RETURN_IF_FAILED(sample->GetSampleDuration(&duration));
		RETURN_IF_FAILED(input->SetSampleTime(time));
		RETURN_IF_FAILED(input->SetSampleDuration(duration));
		RETURN_IF_FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), _texture.get(), 0, FALSE, &mediaBuffer));
		RETURN_IF_FAILED(input->AddBuffer(mediaBuffer.get()));

		if (format == MFVideoFormat_NV12)
		{
			RETURN_IF_FAILED(_converter->ProcessInput(0, input.get(), 0));
			MFT_OUTPUT_DATA_BUFFER buffer{};
			DWORD status = 0;
			HRESULT hr = _converter->ProcessOutput(0, 1, &buffer, &status);
			if (buffer.pEvents) buffer.pEvents->Release();
			wil::com_ptr_nothrow<IMFSample> output;
			output.attach(buffer.pSample);
			RETURN_IF_FAILED(hr);
			RETURN_HR_IF_NULL(E_UNEXPECTED, output.get());
			*outSample = output.detach();
		}
		else
		{
			*outSample = input.detach();
		}

		_frame++;
		return S_OK;
	}

	RETURN_HR_IF_NULL(E_UNEXPECTED, _bitmap.get());
	RETURN_IF_FAILED(sample->GetBufferByIndex(0, &mediaBuffer));
	wil::com_ptr_nothrow<IMF2DBuffer2> buffer2D;
	BYTE* scanline;
	LONG pitch;
	BYTE* start;
	DWORD length;
	RETURN_IF_FAILED(mediaBuffer->QueryInterface(IID_PPV_ARGS(&buffer2D)));
	RETURN_IF_FAILED(buffer2D->Lock2DSize(MF2DBuffer_LockFlags_Write, &scanline, &pitch, &start, &length));

	auto copyBitmap = [&]() -> HRESULT {
		wil::com_ptr_nothrow<IWICBitmapLock> lock;
		RETURN_IF_FAILED(_bitmap->Lock(nullptr, WICBitmapLockRead, &lock));
		UINT stride = 0, size = 0;
		WICInProcPointer pixels = nullptr;
		RETURN_IF_FAILED(lock->GetStride(&stride));
		RETURN_IF_FAILED(lock->GetDataPointer(&size, &pixels));
		RETURN_HR_IF(MF_E_BUFFERTOOSMALL, scanline < start || (size_t)(scanline - start) > length);
		const DWORD available = length - (DWORD)(scanline - start);
		if (format == MFVideoFormat_NV12)
		{
			RETURN_HR_IF(E_INVALIDARG, ((_width | _height) & 1) != 0);
			RETURN_HR_IF(MF_E_BUFFERTOOSMALL, pitch < (LONG)_width ||
				(UINT64)pitch * _height * 3 / 2 > available);
			return RGB32ToNV12(pixels, size, stride, _width, _height, scanline, available, pitch);
		}
		RETURN_HR_IF(E_FAIL, size != available || stride != (UINT)pitch);
		CopyMemory(scanline, pixels, size);
		return S_OK;
	};
	const HRESULT hr = copyBitmap();
	const HRESULT unlock = buffer2D->Unlock2D();
	RETURN_IF_FAILED(hr);
	RETURN_IF_FAILED(unlock);
	if (format == MFVideoFormat_NV12)
		RETURN_IF_FAILED(mediaBuffer->SetCurrentLength(_width * _height * 3 / 2));
	_frame++;
	sample->AddRef();
	*outSample = sample;
	return S_OK;
}
