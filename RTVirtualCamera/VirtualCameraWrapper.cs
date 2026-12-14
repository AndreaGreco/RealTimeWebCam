using System;
using System.Runtime.InteropServices;

namespace RTVirtualCamera
{
    /// <summary>
    /// Mirror of Shared/VCamConfig.h — must match byte-for-byte (x64, no packing surprises).
    /// Filled by the C# app after probing the RTSP source and passed to the Frame Server
    /// via IMFVirtualCamera attributes before Start().
    /// </summary>
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct VCamConfig
    {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 512)]
        public string RtspUrl;   // RTSP source URL

        public uint Width;       // video width  in pixels (0 = use RTSP native)
        public uint Height;      // video height in pixels (0 = use RTSP native)
        public uint FpsNum;      // frame-rate numerator   (0 = default 30)
        public uint FpsDen;      // frame-rate denominator (0 = default 1)
        public Guid Format;      // preferred output subtype (Guid.Empty = NV12 auto)
        public uint Overlay;     // diagnostic frame-counter overlay: 0 = off, 1 = on
    }

    /// <summary>Session state carried over the wire by Shared/VCamStats.h::VCamSessionStateWire.
    /// With the single FFmpeg engine the Frame Server reports Running/Starting based on the
    /// app producer's heartbeat; the reconnect states are legacy but kept for wire stability.</summary>
    public enum FrameServerSessionState : uint
    {
        Stopped = 0,
        Starting = 1,
        Running = 2,
        Reconnecting = 3,
        Failed = 4,
    }

    /// <summary>
    /// Mirror of Shared/VCamStats.h::VCamFrameServerStats (byte-for-byte, Pack=1 to match
    /// the C++ #pragma pack(push,1)). Published ~30x/sec by the Frame Server process
    /// (VirtualCamera.dll, running in svchost.exe) into cross-session shared memory and
    /// read here via RTCamNative's VCam_GetFrameServerStats — see StatsReader.cpp / the
    /// "Live stats (Frame Server -> app)" section in CLAUDE.md.
    /// </summary>
    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct FrameServerStats
    {
        public uint structVersion;
        public int sequence;         // seqlock counter; not meaningful once read into managed memory
        public ulong updatedTickMs;  // GetTickCount64() in the Frame Server process at last publish
        public uint sessionState;    // FrameServerSessionState
        public ulong rxFrames;       // published slots observed by the Frame Server
        public ulong renderedFrames; // cumulative frames actually delivered to the consumer (every RequestSample
                                      // once the first frame has arrived, including re-serves of the same frame)
        public ulong droppedFrames;  // reserved, use ProducerStats for drops
        public ulong declinedFrames; // of renderedFrames, how many re-served the same RTSP frame as last time
                                      // (still delivered — this is a count only, not an actual decline; see
                                      // CLAUDE.md "renderedFrames vs declinedFrames vs rxFrames")
        public double driftMs;       // reserved, use ProducerStats for drift
        public double lastCopyMs;    // cost of the last frame copy (GPU or CPU path)
        public uint width;
        public uint height;
        public uint fpsNum;
        public uint fpsDen;
        public uint hwAccelCapable;  // 1 = a D3D11 device manager was wired up (GPU path can engage)
        public uint hwAccelActive;   // 1 = the last copy actually used the GPU zero-copy path
    }

    // RTCamNative/FfmpegRtspSource.h, independent of the Frame Server mapping.
    [StructLayout(LayoutKind.Sequential)]
    public struct ProducerStats
    {
        public ulong decoded, published, recoveryDrops, failed, skippedPackets;
        public double driftMs;
    }

    /// <summary>Live Frame-Server rates derived from two FrameServerStats snapshots over wall-clock.</summary>
    public struct FrameServerRates
    {
        public bool Available;       // false if no Frame Server session has ever published stats
        public bool Stale;           // true if updatedTickMs stopped advancing (writer likely gone)
        public FrameServerSessionState SessionState;
        public double RenderedFps;
        public double DeclinedFps;   // of RenderedFps, how many were a re-serve of the same RTSP frame (count only)
        public double LastCopyMs;
        public uint Width;
        public uint Height;
        public uint FpsNum;
        public uint FpsDen;
        public bool HwAccelCapable;
        public bool HwAccelActive;
    }

    /// <summary>
    /// RTSP lower-transport preference. Values must match the native
    /// RtspTransport enum in RTCamNative/FfmpegRtspSource.h (ABI for VCam_SetRtspTransport).
    /// </summary>
    public enum RtspTransportMode
    {
        Auto = 0, // UDP preferred, TCP fallback ("udp+tcp")
        Udp = 1,  // force UDP only
        Tcp = 2,  // force TCP only
    }

    /// <summary>
    /// Live connection state of the FFmpeg decode core (preview or producer). Values must
    /// match the native ConnectionState enum in RTCamNative/FfmpegRtspSource.h.
    /// </summary>
    public enum EngineConnectionState
    {
        Idle = 0,         // not started / stopped
        Connecting = 1,   // first connection of the session not established yet
        Streaming = 2,    // frames are flowing
        Reconnecting = 3, // connection lost after streaming; the engine is retrying
    }

    /// <summary>Snapshot of the decode core's connection state, polled by the UI timer.</summary>
    public struct EngineConnectionStatus
    {
        public EngineConnectionState State;
        public uint Attempt;      // connection attempt in progress since frames last flowed (0 while streaming)
        public uint Disconnects;  // how many times an established stream broke this session
        public int LastError;     // last AVERROR code (0 = none)
    }

    public class VirtualCameraWrapper : IDisposable
    {
        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr CreateVirtualCamera();

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void DestroyVirtualCamera(IntPtr vcam);

        [DllImport("kernel32.dll")]
        private static extern uint GetLastError();

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
        private static extern void SetVirtualCameraName(IntPtr vcam, string name);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void SetVirtualCameraConfig(IntPtr vcam, ref VCamConfig config);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int RegisterVCam(IntPtr vcam);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int StartVCam(IntPtr vcam);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int StopVCam(IntPtr vcam);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int UnregisterVCam(IntPtr vcam);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void SetVCamPersistent(IntPtr vcam, int persistent);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int RestartVCam(IntPtr vcam);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void DetachVCam(IntPtr vcam);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
        private static extern int RemovePersistentVCam(string name);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
        private static extern int VCam_GetOfflineImagePath(System.Text.StringBuilder buffer, int cch);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern bool IsVCamRegistered(IntPtr vcam);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern bool IsVCamStarted(IntPtr vcam);

        // Not tied to a specific vcamHandle: this reads a single, global shared-memory
        // channel published by whichever Frame Server session is currently running
        // (see StatsReader.cpp). Returns 0 on success, -1 if nothing has been published
        // yet (camera never started, or no consumer ever opened it).
        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int VCam_GetFrameServerStats(out FrameServerStats stats);

        // FFmpeg user-space producer (the only receive path): RTCamNative decodes the
        // RTSP stream in-process and pushes NV12 frames to the Frame Server via the
        // frame shared memory. See FfmpegExports.cpp.
        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
        private static extern int VCam_StartFfmpegProducer(string url, uint width, uint height, uint fpsNum, uint fpsDen);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int VCam_StopFfmpegProducer();

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void VCam_SetLiveViewWindow(IntPtr hwnd);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int VCam_GetProducerStats(out ProducerStats stats);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int VCam_IsFfmpegProducerHardware();

        // Process-wide FFmpeg engine options (shared by preview + producer). Applied on
        // the next connection open — see FfmpegExports.cpp / FfmpegRtspSource.
        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void VCam_SetRtspTransport(int mode);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void VCam_SetHardwareDecode(int enabled);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void VCam_SetSocketTimeoutMs(int ms);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void VCam_SetReorderQueue(int packets);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void VCam_SetUdpBufferSize(int bytes);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void VCam_SetMaxDelayMs(int ms);

        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern void VCam_SetLatencyCapMs(int ms);

        // Live transport actually carrying the producer's frames: 0 none, 1 UDP, 2 TCP.
        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int VCam_GetActiveTransport();

        // Measured received video bitrate in bits/s (0 until measured / disconnected).
        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern long VCam_GetFfmpegProducerBitrate();

        // Live connection state of the producer (EngineConnectionState) + counters.
        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern int VCam_GetProducerConnectionState(out uint attempt, out uint disconnects, out int lastError);

        // FFmpeg version string (libavutil-owned static storage: returned as IntPtr so
        // the marshaller doesn't try to free it).
        [DllImport("RTCamNative.dll", CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr VCam_GetFfmpegVersion();

        /// <summary>
        /// Version of the FFmpeg libraries loaded by RTCamNative (e.g. "9.1"), or null
        /// if RTCamNative/FFmpeg can't be loaded.
        /// </summary>
        public static string GetFfmpegVersion()
        {
            try
            {
                return Marshal.PtrToStringAnsi(VCam_GetFfmpegVersion());
            }
            catch (Exception)
            {
                return null;
            }
        }

        /// <summary>
        /// Pushes all engine options from Settings.Current into RTCamNative. Static because
        /// the options are process-wide (they configure the shared decode core), not tied
        /// to a camera instance. Call at startup and whenever the settings change; the new
        /// values take effect the next time the preview or the producer opens a connection.
        /// </summary>
        public static void ApplyEngineSettings()
        {
            Settings s = Settings.Current;
            VCam_SetRtspTransport((int)s.RtspTransport);
            VCam_SetHardwareDecode(s.HardwareDecode ? 1 : 0);
            VCam_SetSocketTimeoutMs(s.SocketTimeoutMs);
            VCam_SetReorderQueue(s.ReorderQueueSize);
            VCam_SetUdpBufferSize(s.UdpBufferSize);
            VCam_SetMaxDelayMs(s.MaxDelayMs);
            VCam_SetLatencyCapMs(s.LatencyCapMs);
        }

        /// <summary>Human-readable label for a native active-transport code (0/1/2).</summary>
        public static string TransportLabel(int activeTransport)
        {
            switch (activeTransport)
            {
                case 1: return "UDP";
                case 2: return "TCP";
                default: return null; // not connected
            }
        }

        /// <summary>Live transport carrying the producer's frames ("UDP"/"TCP"), or null.</summary>
        public string GetActiveTransportLabel()
        {
            if (disposed) return null;
            return TransportLabel(VCam_GetActiveTransport());
        }

        /// <summary>Measured received video bitrate in bits/s (0 if unknown/disconnected).</summary>
        public long GetBitrateBps()
        {
            if (disposed) return 0;
            return VCam_GetFfmpegProducerBitrate();
        }

        /// <summary>Live connection state of the producer's decode core (Idle if disposed).</summary>
        public EngineConnectionStatus GetConnectionStatus()
        {
            EngineConnectionStatus s = new EngineConnectionStatus();
            if (disposed) return s;
            uint attempt, disconnects;
            int lastError;
            s.State = (EngineConnectionState)VCam_GetProducerConnectionState(out attempt, out disconnects, out lastError);
            s.Attempt = attempt;
            s.Disconnects = disconnects;
            s.LastError = lastError;
            return s;
        }

        /// <summary>Friendly name the camera is registered with (what Zoom/Teams list).</summary>
        public const string CameraName = "RTSP Virtual Camera";

        /// <summary>
        /// Removes the persistent camera left registered by an earlier run (see
        /// SetPersistent). Blocking (Frame Server round trip): call off the UI thread.
        /// </summary>
        public static bool RemovePersistentCamera()
        {
            return RemovePersistentVCam(CameraName) == 0;
        }

        /// <summary>
        /// Per-user file the Frame Server shows instead of the default synthetic
        /// frame (%LOCALAPPDATA%\RTVirtualCamera\offline-image.png — Shared/VCamConfig.h).
        /// </summary>
        public static string GetOfflineImagePath()
        {
            var sb = new System.Text.StringBuilder(1024);
            return VCam_GetOfflineImagePath(sb, sb.Capacity) > 0 ? sb.ToString() : null;
        }

        private IntPtr vcamHandle;
        private bool persistent = false;
        private bool disposed = false;
        // A finalizer or late Dispose must never stop another wrapper's producer.
        // Keep only an identity token here so the owner can still be finalized.
        private static readonly object producerLock = new object();
        private static object producerOwner;
        private readonly object producerToken = new object();

        // Previous Frame-Server snapshot + timestamp, for deriving live fps from
        // counter deltas — same approach as VideoPlayerWrapper.TryGetRates.
        private ProducerStats prevProducer;
        private long prevProducerMs;
        private FrameServerStats prevFrameServerStats;
        private long prevFrameServerStatsMs = 0;
        private bool hasPrevFrameServerStats = false;

        public uint LastWin32Error { get; private set; }

        public VirtualCameraWrapper()
        {
            vcamHandle = CreateVirtualCamera();
            if (vcamHandle == IntPtr.Zero)
                throw new InvalidOperationException("Failed to create virtual camera instance");
        }

        ~VirtualCameraWrapper() { Dispose(false); }

        public void SetCameraName(string name)
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            if (vcamHandle != IntPtr.Zero && !string.IsNullOrEmpty(name))
                SetVirtualCameraName(vcamHandle, name);
        }

        /// <summary>
        /// Sets the full camera configuration (URL, resolution, fps, format).
        /// Must be called before Register().
        /// </summary>
        public void SetConfig(VCamConfig config)
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            if (vcamHandle != IntPtr.Zero)
                SetVirtualCameraConfig(vcamHandle, ref config);
        }

        /// <summary>
        /// Persistent = the camera stays registered after the app closes, so
        /// Zoom/Teams keep it selected and show the offline frame meanwhile. Must be
        /// called before Register(). Dispose() then only detaches from it.
        /// </summary>
        public void SetPersistent(bool value)
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            persistent = value;
            if (vcamHandle != IntPtr.Zero)
                SetVCamPersistent(vcamHandle, value ? 1 : 0);
        }

        public bool IsPersistent { get { return persistent; } }

        /// <summary>Stop + Start so the Frame Server re-reads the config attributes.</summary>
        public bool Restart()
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            if (vcamHandle == IntPtr.Zero) return false;
            int result = RestartVCam(vcamHandle);
            LastWin32Error = GetLastError();
            return result == 0;
        }

        public bool Register()
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            if (vcamHandle == IntPtr.Zero) return false;
            int result = RegisterVCam(vcamHandle);
            LastWin32Error = GetLastError();
            return result == 0;
        }

        public bool Start()
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            if (vcamHandle == IntPtr.Zero) return false;
            int result = StartVCam(vcamHandle);
            LastWin32Error = GetLastError();
            return result == 0;
        }

        public bool Stop()
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            if (vcamHandle == IntPtr.Zero) return false;
            int result = StopVCam(vcamHandle);
            LastWin32Error = GetLastError();
            return result == 0;
        }

        public bool Unregister()
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            if (vcamHandle == IntPtr.Zero) return false;
            int result = UnregisterVCam(vcamHandle);
            LastWin32Error = GetLastError();
            return result == 0;
        }

        /// <summary>
        /// Starts the user-space FFmpeg producer: the app decodes the RTSP stream and
        /// streams NV12 frames to the Frame Server via shared memory. Call after Start()
        /// succeeds. width/height must match the VCamConfig sent.
        /// </summary>
        public bool StartFfmpegProducer(string url, uint width, uint height, uint fpsNum, uint fpsDen)
        {
            if (disposed) throw new ObjectDisposedException(nameof(VirtualCameraWrapper));
            lock (producerLock)
            {
                if (producerOwner != null && producerOwner != producerToken)
                    return false;
                bool started = VCam_StartFfmpegProducer(url, width, height, fpsNum, fpsDen) == 0;
                producerOwner = started ? producerToken : null;
                return started;
            }
        }

        /// <summary>Stops the user-space FFmpeg producer (no-op if it was never started).</summary>
        public void StopFfmpegProducer()
        {
            if (disposed) return;
            lock (producerLock)
            {
                if (producerOwner != producerToken) return;
                VCam_StopFfmpegProducer();
                producerOwner = null;
            }
        }

        /// <summary>
        /// Shows the frames the producer sends to the camera in the given panel (throttled,
        /// paused while the window is minimized), or stops with IntPtr.Zero. Call on the UI
        /// thread after StartFfmpegProducer; StopFfmpegProducer also stops it.
        /// </summary>
        public void SetLiveViewWindow(IntPtr hwnd)
        {
            if (disposed) return;
            lock (producerLock)
            {
                if (producerOwner == producerToken)
                    VCam_SetLiveViewWindow(hwnd);
            }
        }

        /// <summary>True if the FFmpeg producer's last frame was hardware-decoded (d3d11va).</summary>
        public bool IsFfmpegProducerHardware()
        {
            if (disposed) return false;
            return VCam_IsFfmpegProducerHardware() == 1;
        }

        public bool IsRegistered
        {
            get { return !disposed && vcamHandle != IntPtr.Zero && IsVCamRegistered(vcamHandle); }
        }

        public bool IsStarted
        {
            get { return !disposed && vcamHandle != IntPtr.Zero && IsVCamStarted(vcamHandle); }
        }

        // Independent of consumer activity. A missing mapping is a publication
        // failure, while panel throttling never counts as a webcam drop.
        public bool TryGetProducerRates(out ProducerStats now, out double rx, out double drop)
        {
            now = default;
            rx = drop = double.NaN;
            if (disposed || VCam_GetProducerStats(out now) != 0)
            {
                prevProducerMs = 0;
                return false;
            }

            long tick = Environment.TickCount64;
            if (prevProducerMs != 0 && tick > prevProducerMs && now.decoded >= prevProducer.decoded &&
                now.recoveryDrops >= prevProducer.recoveryDrops && now.failed >= prevProducer.failed)
            {
                double seconds = (tick - prevProducerMs) / 1000.0;
                rx = (now.decoded - prevProducer.decoded) / seconds;
                drop = ((now.recoveryDrops - prevProducer.recoveryDrops) + (now.failed - prevProducer.failed)) / seconds;
            }
            prevProducer = now;
            prevProducerMs = tick;
            return true;
        }

        // Live Frame-Server rates: call on a UI timer (see MainForm.StatsTimer_Tick).
        // fps are derived from counter deltas since the previous call, so the cadence
        // of your timer sets the averaging window. "Stale" is set once updatedTickMs
        // stops advancing for longer than a couple of polling intervals, which
        // distinguishes "camera stopped" from "app briefly missed a poll".
        private const ulong StaleAfterMs = 3000;

        public bool TryGetFrameServerRates(out FrameServerRates rates)
        {
            rates = default(FrameServerRates);

            FrameServerStats now;
            if (disposed || VCam_GetFrameServerStats(out now) != 0)
            {
                hasPrevFrameServerStats = false;
                return false;
            }

            rates.Available = true;
            rates.SessionState = (FrameServerSessionState)now.sessionState;
            rates.LastCopyMs = now.lastCopyMs;
            rates.Width = now.width;
            rates.Height = now.height;
            rates.FpsNum = now.fpsNum;
            rates.FpsDen = now.fpsDen;
            rates.HwAccelCapable = now.hwAccelCapable != 0;
            rates.HwAccelActive = now.hwAccelActive != 0;

            ulong nowTickMs64 = (ulong)Environment.TickCount64;
            rates.Stale = nowTickMs64 > now.updatedTickMs && (nowTickMs64 - now.updatedTickMs) > StaleAfterMs;

            long nowTicks = Environment.TickCount64;
            if (hasPrevFrameServerStats)
            {
                double secs = (nowTicks - prevFrameServerStatsMs) / 1000.0;
                if (secs > 0.0 && now.renderedFrames >= prevFrameServerStats.renderedFrames &&
                    now.declinedFrames >= prevFrameServerStats.declinedFrames)
                {
                    rates.RenderedFps = (now.renderedFrames - prevFrameServerStats.renderedFrames) / secs;
                    rates.DeclinedFps = (now.declinedFrames - prevFrameServerStats.declinedFrames) / secs;
                }
            }

            prevFrameServerStats = now;
            prevFrameServerStatsMs = nowTicks;
            hasPrevFrameServerStats = true;
            return true;
        }

        public void Dispose()
        {
            Dispose(true);
            GC.SuppressFinalize(this);
        }

        protected virtual void Dispose(bool disposing)
        {
            if (!disposed)
            {
                // Stop the user-space producer first (if the FFmpeg engine was running)
                // so its decode thread and RTSP connection are torn down cleanly.
                try { StopFfmpegProducer(); } catch { /* native may already be unloaded */ }

                if (vcamHandle != IntPtr.Zero)
                {
                    if (persistent)
                    {
                        // Leave the camera registered and enabled; the Frame Server shows
                        // the offline frame until the app (re)attaches to it.
                        DetachVCam(vcamHandle);
                    }
                    else
                    {
                        if (IsStarted) StopVCam(vcamHandle);
                        if (IsRegistered) UnregisterVCam(vcamHandle);
                    }
                    DestroyVirtualCamera(vcamHandle);
                    vcamHandle = IntPtr.Zero;
                }
                disposed = true;
            }
        }
    }
}
