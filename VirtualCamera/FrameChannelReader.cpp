#include "pch.h"
#include "FrameChannelReader.h"
#include "WinTrace.h"
#include <mfapi.h>
#include <sddl.h>
#include <atomic>

#pragma comment(lib, "advapi32.lib")

FrameChannelReader& FrameChannelReader::Instance()
{
	static FrameChannelReader instance;
	return instance;
}

FrameChannelReader::~FrameChannelReader()
{
	if (_header)
		UnmapViewOfFile(_header);
	if (_mapping)
		CloseHandle(_mapping);
	if (_frameReadyEvent)
		CloseHandle(_frameReadyEvent);
}

// Local Service (the Frame Server) full control; Interactive Users read+write (the
// app is the writer). Mirrors StatsPublisher::BuildStatsSecurityDescriptor, but the
// app needs WRITE here, not just read — hence GRGW for IU instead of GR for WD.
static PSECURITY_DESCRIPTOR BuildFramesSecurityDescriptor()
{
	PSECURITY_DESCRIPTOR sd = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
		L"D:(A;;GA;;;LS)(A;;GRGW;;;IU)", SDDL_REVISION_1, &sd, nullptr))
	{
		WINTRACE(L"FrameChannelReader::BuildFramesSecurityDescriptor - failed, error=%u", GetLastError());
		return nullptr;
	}
	return sd;
}

// Creates the frame-ready event next to the mapping, same "service creates, app opens"
// reason. Interactive Users get SYNCHRONIZE | EVENT_MODIFY_STATE (0x00100002): enough
// to SetEvent, nothing more. Failure only loses the optimization — the timer still
// drives delivery — so it is traced, not propagated.
void FrameChannelReader::EnsureFrameReadyEvent()
{
	if (_frameReadyEvent)
		return;

	PSECURITY_DESCRIPTOR sd = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
		L"D:(A;;GA;;;LS)(A;;0x00100002;;;IU)", SDDL_REVISION_1, &sd, nullptr))
	{
		WINTRACE(L"FrameChannelReader::EnsureFrameReadyEvent - security descriptor failed, error=%u", GetLastError());
		sd = nullptr;
	}
	SECURITY_ATTRIBUTES sa{ sizeof(sa), sd, FALSE };

	HANDLE ev = CreateEventW(sd ? &sa : nullptr, FALSE /*auto-reset*/, FALSE, VCAM_FRAMES_EVENT_NAME);
	DWORD err = GetLastError();
	if (sd)
		LocalFree(sd);

	if (!ev)
	{
		WINTRACE(L"FrameChannelReader::EnsureFrameReadyEvent - CreateEventW failed, error=%u", err);
		return;
	}
	_frameReadyEvent = ev;
	WINTRACE(L"FrameChannelReader::EnsureFrameReadyEvent - frame-ready event created (reused existing=%d)",
		err == ERROR_ALREADY_EXISTS);
}

bool FrameChannelReader::EnsureMapped(uint32_t width, uint32_t height, uint32_t fpsNum, uint32_t fpsDen)
{
	static winrt::slim_mutex activationLock;
	winrt::slim_lock_guard lock(activationLock);
	if (!VCamFrameChannel_ValidGeometry(width, height))
	{
		WINTRACE(L"FrameChannelReader::EnsureMapped - geometry %ux%u out of range", width, height);
		return false;
	}

	auto stampHeader = [&](VCamFrameChannelHeader* header) {
		// Serialize only the metadata update with CommitWrite. Bound the wait
		// in case a producer exited while holding an odd sequence.
		const auto start = GetTickCount64();
		while (!VCamFrameChannel_TryClaim(header, header->publishSeq))
		{
			if (GetTickCount64() - start >= 100)
			{
				WINTRACE(L"FrameChannelReader::EnsureMapped - header busy");
				return false;
			}
			SwitchToThread();
		}
		header->structVersion = VCAM_FRAMES_STRUCT_VERSION;
		header->width = width;
		header->height = height;
		header->stride = width; // tightly packed NV12
		header->fpsNum = fpsNum;
		header->fpsDen = fpsDen;
		header->format = MFVideoFormat_NV12;
		header->slotCount = VCAM_FRAMES_SLOT_COUNT;
		header->bytesPerSlot = uint32_t(VCamFrameChannel_SlotBytes(width, height)); // page-rounded
		header->latestSlot = -1;
		// Skip a full ring so even an in-flight reader detects a reset after
		// the first new frame. Only the session statistics restart at zero.
		// Seed a new section once so separate mapping lifetimes can share
		// one trace. frameSeq - framesWritten stays constant until reset.
		if (!header->frameSeq)
		{
			LARGE_INTEGER seed{};
			QueryPerformanceCounter(&seed);
			header->frameSeq = uint64_t(seed.QuadPart);
		}
		header->frameSeq += VCAM_FRAMES_SLOT_COUNT;
		header->producerHeartbeatTickMs = 0;
		header->framesWritten = 0;
		InterlockedIncrement(&header->publishSeq); // -> even
		return true;
	};

	if (_header)
	{
		// Already mapped (fixed max size). Always re-stamp, even with the same geometry:
		// otherwise the previous session's latestSlot/heartbeat stay live and its last
		// frame can be served as "fresh" for up to 2s.
		if (!stampHeader(_header))
			return false;
		EnsureFrameReadyEvent(); // no-op if already created; retries a past failure
		return true;
	}

	PSECURITY_DESCRIPTOR sd = BuildFramesSecurityDescriptor();
	SECURITY_ATTRIBUTES sa{ sizeof(sa), sd, FALSE };

	const uint32_t size = VCamFrameChannel_MaxMappingSize();
	HANDLE mapping = CreateFileMappingW(
		INVALID_HANDLE_VALUE, sd ? &sa : nullptr, PAGE_READWRITE,
		0, size, VCAM_FRAMES_MAPPING_NAME);
	DWORD createErr = GetLastError();
	if (sd)
		LocalFree(sd);

	if (!mapping)
	{
		WINTRACE(L"FrameChannelReader::EnsureMapped - CreateFileMappingW failed, error=%u", createErr);
		return false;
	}

	void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size);
	if (!view)
	{
		WINTRACE(L"FrameChannelReader::EnsureMapped - MapViewOfFile failed, error=%u", GetLastError());
		CloseHandle(mapping);
		return false;
	}

	// A new pagefile mapping is zero-filled. On reuse preserve publishSeq.
	auto* header = static_cast<VCamFrameChannelHeader*>(view);
	if (!stampHeader(header))
	{
		UnmapViewOfFile(view);
		CloseHandle(mapping);
		return false;
	}
	_mapping = mapping;
	_header = header;
	WINTRACE(L"FrameChannelReader::EnsureMapped - mapping ready %ux%u (reused existing=%d)",
		width, height, createErr == ERROR_ALREADY_EXISTS);
	EnsureFrameReadyEvent();
	return true;
}

bool FrameChannelReader::AcquireLatest(const uint8_t** ppSlot, uint32_t* width, uint32_t* height, uint32_t* stride,
                                       uint64_t* frameSeq, uint64_t* framesWritten, uint64_t* heartbeatTickMs)
{
	if (!_header || !ppSlot)
		return false;

	VCamFrameChannelHeader snapshot{};
	if (!VCamFrameChannel_Snapshot(_header, snapshot) || snapshot.latestSlot < 0)
		return false;

	*ppSlot = VCamFrameChannel_SlotPtr(_header, uint32_t(snapshot.latestSlot), snapshot.bytesPerSlot);
	if (width) *width = snapshot.width;
	if (height) *height = snapshot.height;
	if (stride) *stride = snapshot.stride;
	if (frameSeq) *frameSeq = snapshot.frameSeq;
	if (framesWritten) *framesWritten = snapshot.framesWritten;
	if (heartbeatTickMs) *heartbeatTickMs = snapshot.producerHeartbeatTickMs;
	return true;
}

bool FrameChannelReader::IsSlotStillValid(uint64_t acquiredFrameSeq) const
{
	std::atomic_thread_fence(std::memory_order_acquire);
	VCamFrameChannelHeader snapshot{};
	return _header && VCamFrameChannel_Snapshot(_header, snapshot)
		&& snapshot.latestSlot >= 0
		&& snapshot.frameSeq - acquiredFrameSeq < VCAM_FRAMES_SLOT_COUNT - 1;
}
