#include "FrameChannelWriter.h"
#include "Logger.h"
#include <cstring>
#include <cstdio>

FrameChannelWriter::~FrameChannelWriter()
{
	Close();
}

// Opens the Frame Server's frame-ready event for SetEvent only. Called per frame via
// EnsureOpen, so a missing event (older Frame Server, creation failed) is retried
// at most once a second rather than on every frame.
void FrameChannelWriter::TryOpenFrameReadyEvent()
{
	if (_frameReadyEvent)
		return;
	const ULONGLONG now = GetTickCount64();
	if (_lastEventOpenTick != 0 && now - _lastEventOpenTick < 1000)
		return;
	_lastEventOpenTick = now;

	_frameReadyEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, VCAM_FRAMES_EVENT_NAME);
	if (_frameReadyEvent)
		DebugLog("FrameChannelWriter - frame-ready event opened");
}

bool FrameChannelWriter::EnsureOpen()
{
	if (_header)
	{
		TryOpenFrameReadyEvent();
		return true;
	}

	// FILE_MAP_WRITE implies read on a PAGE_READWRITE section. The Frame Server's
	// DACL grants Interactive Users read+write, so this succeeds for the app's
	// (non-elevated) interactive process once the mapping exists.
	HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE | FILE_MAP_READ, FALSE, VCAM_FRAMES_MAPPING_NAME);
	if (!mapping)
		return false; // not created yet (or access denied) — caller retries

	void* view = MapViewOfFile(mapping, FILE_MAP_WRITE | FILE_MAP_READ, 0, 0, VCamFrameChannel_MaxMappingSize());
	if (!view)
	{
		CloseHandle(mapping);
		return false;
	}

	auto* header = static_cast<VCamFrameChannelHeader*>(view);
	// The Frame Server stamps the header before the app can meaningfully write.
	// If it looks half-initialized, back off and retry on the next call.
	VCamFrameChannelHeader snapshot{};
	if (!VCamFrameChannel_Snapshot(header, snapshot))
	{
		UnmapViewOfFile(view);
		CloseHandle(mapping);
		return false;
	}

	_mapping = mapping;
	_header = header;
	DebugLog("FrameChannelWriter::EnsureOpen - mapping opened");
	TryOpenFrameReadyEvent();
	return true;
}

void FrameChannelWriter::WriteFrame(const uint8_t* srcY, int srcStrideY,
                                    const uint8_t* srcUV, int srcStrideUV,
                                    uint32_t width, uint32_t height)
{
	if (!srcY || !srcUV)
		return;

	uint8_t* dst[2] = {};
	int dstStride[2] = {};
	if (!BeginWrite(width, height, dst, dstStride))
		return;

	const uint32_t copyBytes = width; // per-row payload for both Y and interleaved-UV planes
	// Y plane: height rows.
	for (uint32_t row = 0; row < height; ++row)
		memcpy(dst[0] + (size_t)row * dstStride[0], srcY + (size_t)row * srcStrideY, copyBytes);
	// UV plane (interleaved): height/2 rows.
	for (uint32_t row = 0; row < height / 2; ++row)
		memcpy(dst[1] + (size_t)row * dstStride[1], srcUV + (size_t)row * srcStrideUV, copyBytes);

	CommitWrite();
}

bool FrameChannelWriter::BeginWrite(uint32_t width, uint32_t height, uint8_t* data[2], int linesize[2])
{
	_pendingSlot = -1;
	if (!_header || !data || !linesize)
		return false;

	VCamFrameChannelHeader snapshot{};
	if (!VCamFrameChannel_Snapshot(_header, snapshot))
		return false;
	if (width != snapshot.width || height != snapshot.height)
	{
		if (!_geometryMismatch)
		{
			char msg[192];
			sprintf_s(msg, "FrameChannelWriter::BeginWrite - geometry mismatch, skipping frames "
				"(frame %ux%u, header %ux%u stride=%u slots=%u bytesPerSlot=%u)",
				width, height, snapshot.width, snapshot.height, snapshot.stride, snapshot.slotCount, snapshot.bytesPerSlot);
			DebugLog(msg);
			_geometryMismatch = true;
		}
		return false;
	}
	if (_geometryMismatch)
	{
		DebugLog("FrameChannelWriter::BeginWrite - geometry matches the header again, resuming writes");
		_geometryMismatch = false;
	}

	const uint32_t next = uint32_t(snapshot.latestSlot + 1) % snapshot.slotCount;
	data[0] = VCamFrameChannel_SlotPtr(_header, next, snapshot.bytesPerSlot);
	data[1] = data[0] + uint64_t(snapshot.stride) * height;
	linesize[0] = linesize[1] = int(snapshot.stride);
	_pendingSeq = snapshot.publishSeq;
	_pendingSlot = (long)next;
	return true;
}

void FrameChannelWriter::AbortWrite()
{
	_pendingSlot = -1; // nothing was published; the slot is simply reused next time
}

bool FrameChannelWriter::CommitWrite(CommitInfo* trace)
{
	if (!_header || _pendingSlot < 0)
		return false;
	const long slot = _pendingSlot;
	_pendingSlot = -1;

	// A reset advances publishSeq even for identical geometry. Never retry
	// with a newer sequence: these pixels belong to the old snapshot.
	if (!VCamFrameChannel_TryClaim(_header, _pendingSeq))
		return false;
	_header->latestSlot = slot;
	_header->frameSeq++;
	_header->framesWritten++;
	_header->producerHeartbeatTickMs = GetTickCount64();
	if (trace)
	{
		trace->frameSeq = _header->frameSeq;
		trace->session = trace->frameSeq - _header->framesWritten;
		LARGE_INTEGER now{};
		QueryPerformanceCounter(&now);
		trace->qpc = now.QuadPart;
	}
	InterlockedIncrement(&_header->publishSeq); // -> even

	// Wake the Frame Server only once the publish is complete (auto-reset event).
	if (_frameReadyEvent)
		SetEvent(_frameReadyEvent);
	return true;
}

void FrameChannelWriter::Close()
{
	if (_header)
	{
		UnmapViewOfFile(_header);
		_header = nullptr;
	}
	if (_mapping)
	{
		CloseHandle(_mapping);
		_mapping = nullptr;
	}
	if (_frameReadyEvent)
	{
		CloseHandle(_frameReadyEvent);
		_frameReadyEvent = nullptr;
	}
	_lastEventOpenTick = 0;
	_geometryMismatch = false;
	_pendingSlot = -1;
}
