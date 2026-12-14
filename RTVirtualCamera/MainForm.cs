using System;
using System.Drawing;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace RTVirtualCamera
{
    public partial class MainForm : Form
    {
        private const int ProbeTimeoutMs = 8000;

        // Hard caps (seconds) on the modal wait dialogs. Every wait the user sees has a
        // countdown and a timeout: if the worker is still busy when it elapses, the dialog
        // closes, the user is told, and the UI stays usable — the work itself keeps running
        // on its worker thread (native joins can't be aborted) and is tidied up when it ends.
        // Sized to the engine's own bounds: open = probe + RTSP open (each ≤ a few socket
        // timeouts), stop = decode-thread join (≤ one socket timeout thanks to the watchdog)
        // plus the Frame Server teardown.
        private const int OpenTimeoutSec = 30;
        private const int StartTimeoutSec = 30;
        private const int StopTimeoutSec = 20;

        private VideoPlayerWrapper videoPlayer;
        private VirtualCameraWrapper virtualCamera;
        private bool isVCamRunning = false;
        // True while the preview decode is live on videoPanel. Drives the preview button's
        // toggle label (Start/Stop Preview); mutually exclusive with isVCamRunning because
        // the preview and the virtual-camera producer share the single RTSP decode core.
        private bool isPreviewRunning = false;
        private StreamInfo streamInfo;

        // Live diagnostics timer for the side panel. The panel itself (statsPanel with
        // the connList / statsList tables) lives in MainForm.Designer.cs so it shows up
        // in the Windows Forms designer; this timer just refreshes the values.
        private System.Windows.Forms.Timer statsTimer;

        // True while an async start/stop transition is running. All the blocking native
        // work (probe, RTSP open, Frame Server start/stop, thread joins) now runs on a
        // worker thread so the UI thread stays responsive; this flag serves two purposes:
        //   - re-entrancy guard: the Play / Start-VCam buttons are disabled while it is set;
        //   - it pauses StatsTimer_Tick so the timer never reads a videoPlayer / virtualCamera
        //     object that a worker thread is concurrently tearing down or setting up.
        private bool isBusy;
        private Task pendingCleanup = Task.CompletedTask;

        // startVCamButton's enabled state captured at BeginBusy() and restored by EndBusy(),
        // so a transient disable-while-busy does not lose the button's real availability.
        private bool savedStartVCamEnabled;

        private sealed class SourceProbeResult
        {
            public bool Success { get; set; }
            public string UserMessage { get; set; }
            public string TechnicalDetails { get; set; }
            public StreamInfo[] Streams { get; set; }
            public ConnectionInfo Connection { get; set; }
            public bool HasConnection { get; set; }
        }

        public MainForm()
        {
            InitializeComponent();

            ApplyLocalizedTexts();
            InitializeVideoPlayer();
            InitializeStatsTimer();
            videoPanel.Resize += VideoPanel_Resize;
            Shown += MainForm_Shown;
        }

        // The two tables (connList / statsList) and their container (statsPanel) are
        // defined in MainForm.Designer.cs with their fixed rows (each ListViewItem
        // carries a Name key used by SetRow). Here we only drive the refresh timer.
        private void InitializeStatsTimer()
        {
            EnableDoubleBuffering(connList);
            EnableDoubleBuffering(statsList);

            statsTimer = new System.Windows.Forms.Timer { Interval = 500 };
            statsTimer.Tick += StatsTimer_Tick;
            statsTimer.Start();
        }

        private static string FormatDrift(double ms) => double.IsFinite(ms) ? ms.ToString("+0;-0;0") : "—";

        private static void SetRow(ListView lv, string key, string value)
        {
            ListViewItem[] found = lv.Items.Find(key, false);
            if (found.Length == 0)
                return;

            string text = string.IsNullOrEmpty(value) ? "—" : value;
            // Only touch the cell when the text actually changed: an unchanged assignment
            // still invalidates/repaints the row, and most rows are static between ticks.
            if (found[0].SubItems[1].Text != text)
                found[0].SubItems[1].Text = text;
        }

        // Enables the protected Control.DoubleBuffered on a ListView (not exposed publicly)
        // so its single batched repaint is flicker-free.
        private static void EnableDoubleBuffering(Control control)
        {
            try
            {
                typeof(Control).InvokeMember("DoubleBuffered",
                    System.Reflection.BindingFlags.SetProperty
                        | System.Reflection.BindingFlags.Instance
                        | System.Reflection.BindingFlags.NonPublic,
                    null, control, new object[] { true });
            }
            catch
            {
                // Non-critical: BeginUpdate/EndUpdate already suppresses most of the flicker.
            }
        }

        private void ApplyConnectionInfo(SourceProbeResult probe)
        {
            if (probe == null || !probe.HasConnection || probe.Connection.valid == 0)
                return;

            ConnectionInfo c = probe.Connection;

            string codec = c.videoCodec ?? string.Empty;
            if (!string.IsNullOrEmpty(c.profile))
                codec = (codec.Length > 0 ? codec + " (" + c.profile + ")" : c.profile);

            string fps = c.fpsDen > 0
                ? (c.fpsNum / (double)c.fpsDen).ToString("0.##")
                : null;

            connList.BeginUpdate();
            try
            {
                SetRow(connList, "container", c.container);
                SetRow(connList, "transport", c.transport);
                SetRow(connList, "codec", codec);
                SetRow(connList, "pixfmt", c.pixelFormat);
                SetRow(connList, "resolution",
                    (c.width > 0 && c.height > 0) ? c.width + "×" + c.height : null);
                SetRow(connList, "fps", fps);
                SetRow(connList, "bitrate", FormatBitrate(c.bitrate));
            }
            finally
            {
                connList.EndUpdate();
            }
        }

        // Formats a bits/s value for the connection table; "n/a" for <= 0.
        private static string FormatBitrate(long bps)
        {
            if (bps <= 0)
                return AppStrings.Get("Value_NotAvailable");
            if (bps >= 1000000)
                return (bps / 1000000.0).ToString("0.0") + " Mbps";
            return (bps / 1000.0).ToString("0") + " kbps";
        }

        // Mirrors the active engine settings into the connection table so the user can
        // see exactly what is in use (values are language-neutral: numbers + units).
        private void UpdateSettingsRows()
        {
            Settings s = Settings.Current;
            SetRow(connList, "cfgTransport", TransportModeLabel(s.RtspTransport));
            SetRow(connList, "cfgHw", s.HardwareDecode ? "on" : "off");
            SetRow(connList, "cfgTimeout", s.SocketTimeoutMs + " ms");
            SetRow(connList, "cfgReorder", s.ReorderQueueSize + " pkt");
            SetRow(connList, "cfgBuffer", (s.UdpBufferSize / 1024) + " KB");
            SetRow(connList, "cfgMaxDelay", s.MaxDelayMs + " ms");
            SetRow(connList, "cfgLatency", s.LatencyCapMs + " ms");
        }

        private static string TransportModeLabel(RtspTransportMode mode)
        {
            switch (mode)
            {
                case RtspTransportMode.Udp: return "UDP";
                case RtspTransportMode.Tcp: return "TCP";
                default: return "Auto";
            }
        }

        // Enters a busy transition: disables the action buttons and pauses the stats timer
        // work so no worker thread and the UI thread touch the same native object at once.
        private void BeginBusy()
        {
            isBusy = true;
            UseWaitCursor = true;
            savedStartVCamEnabled = startVCamButton.Enabled;
            playButton.Enabled = false;
            startVCamButton.Enabled = false;
        }

        // Leaves a busy transition. startVCamButton is restored to whatever the handler left
        // in savedStartVCamEnabled (a successful start/stop sets it to true before this runs);
        // the preview button's label and enabled state are reconciled from the current
        // preview/vcam state by RefreshActionButtons.
        private void EndBusy()
        {
            if (IsDisposed)
                return;
            UseWaitCursor = false;
            if (!pendingCleanup.IsCompleted)
            {
                // A timeout closes the dialog, but the worker still owns the
                // camera and preview. Keep only the conflicting actions disabled.
                _ = FinishCleanupAsync(pendingCleanup);
                return;
            }
            if (isPreviewRunning && !videoPlayer.IsCurrentlyPlaying)
            {
                // A late camera start may have stopped the preview before rollback.
                isPreviewRunning = false;
                SetPreviewStatus(AppStrings.Get("Preview_Inactive"));
            }
            pendingCleanup = Task.CompletedTask;
            isBusy = false;
            startVCamButton.Enabled = savedStartVCamEnabled;
            RefreshActionButtons();
        }

        private async Task FinishCleanupAsync(Task cleanup)
        {
            try { await cleanup; }
            catch (Exception ex) { System.Diagnostics.Debug.WriteLine("Late cleanup failed: " + ex.Message); }
            if (!IsDisposed && pendingCleanup == cleanup)
                EndBusy();
        }

        // Reconciles the preview button with the resting state after a transition. The button
        // is a toggle: its label is Start/Stop Preview depending on isPreviewRunning, and it is
        // disabled entirely while the virtual camera is running — the producer owns the single
        // RTSP decode core, so a preview can never run alongside it. Not called while isBusy;
        // BeginBusy/EndBusy own the buttons during a transition.
        private void RefreshActionButtons()
        {
            playButton.Text = isPreviewRunning
                ? AppStrings.Get("Button_StopPreview")
                : AppStrings.Get("Button_StartPreview");
            playButton.Enabled = !isVCamRunning;
        }

        // Shows the modal wait dialog while `work` runs on its worker thread, and returns once
        // the work finishes. ShowDialog() pumps a nested message loop, so the UI stays live (and
        // the dialog's countdown animates) while this line blocks the calling async method.
        // With countdownSeconds > 0 the dialog counts down and returns true if it elapses before
        // the work completes (a timeout the caller must honour); otherwise it returns false.
        private bool RunWaitDialog(string message, int countdownSeconds, Task work)
        {
            if (work.IsCompleted)
                return false;

            using (WaitDialog dlg = new WaitDialog(message, countdownSeconds, work))
            {
                dlg.ShowDialog(this);
                return dlg.TimedOut;
            }
        }

        private void StatsTimer_Tick(object sender, EventArgs e)
        {
            // While a start/stop transition is running the native objects may be mid-teardown
            // on a worker thread — skip this tick rather than race it.
            if (isBusy)
                return;

            // Suspend drawing on both tables while we rewrite their cells, so the whole
            // tick produces a single repaint instead of one per changed cell (flicker).
            connList.BeginUpdate();
            statsList.BeginUpdate();
            try
            {
                // Reflect the *actual* live RTSP transport (UDP/TCP) in the connection
                // table, overriding the probe's guess once frames are flowing. Null while
                // not connected — then the probed value stays.
                string activeTransport = isVCamRunning
                    ? (virtualCamera != null ? virtualCamera.GetActiveTransportLabel() : null)
                    : (videoPlayer != null ? videoPlayer.GetActiveTransportLabel() : null);
                if (!string.IsNullOrEmpty(activeTransport))
                    SetRow(connList, "transport", activeTransport);

                // Live measured bitrate (the SDP rarely advertises one, so the probe's
                // value is usually n/a). Overrides the connection row once frames flow.
                long liveBps = isVCamRunning
                    ? (virtualCamera != null ? virtualCamera.GetBitrateBps() : 0)
                    : (videoPlayer != null ? videoPlayer.GetBitrateBps() : 0);
                if (liveBps > 0)
                    SetRow(connList, "bitrate", FormatBitrate(liveBps));

                // Reflect the engine settings currently in use.
                UpdateSettingsRows();

                // Connection-loss / retry feedback (overlay on the video panel + the
                // "state" row). Computed first so it can override the state row below.
                string connStateRow = UpdateConnectionStatus();

                if (isVCamRunning)
                {
                    if (virtualCamera != null && virtualCamera.TryGetProducerRates(out var producer, out var rx, out var drop))
                    {
                        SetRow(statsList, "rx", double.IsNaN(rx) ? "—" : rx.ToString("0.0"));
                        SetRow(statsList, "drop", double.IsNaN(drop) ? "—" : drop.ToString("0.0"));
                        SetRow(statsList, "drift", FormatDrift(producer.driftMs));
                    }
                    else
                    {
                        SetRow(statsList, "rx", "—");
                        SetRow(statsList, "drop", "—");
                        SetRow(statsList, "drift", "—");
                    }

                    FrameServerRates fr;
                    if (virtualCamera != null && virtualCamera.TryGetFrameServerRates(out fr) && fr.Available)
                    {
                        // Decode happens in the app producer (GPU via d3d11va, or software);
                        // the Frame Server's own frame-channel copy is always CPU.
                        bool ffmpegHw = virtualCamera.IsFfmpegProducerHardware();
                        SetRow(statsList, "state", fr.Stale ? AppStrings.Get("Stats_State_WaitingStale") : AppStrings.Get("Stats_State_CameraActive"));
                        SetRow(statsList, "engine", ffmpegHw ? "FFmpeg HW" : "FFmpeg SW");
                        SetRow(statsList, "decode", ffmpegHw ? "GPU (d3d11va)" : "CPU (software)");
                        SetRow(statsList, "render", fr.RenderedFps.ToString("0.0"));
                        SetRow(statsList, "dup", fr.DeclinedFps.ToString("0.0"));
                        SetRow(statsList, "proc", fr.LastCopyMs.ToString("0.0"));
                    }
                    else
                    {
                        SetRow(statsList, "state", AppStrings.Get("Stats_State_WaitingStats"));
                    }
                }
                else
                {
                    PreviewRates r;
                    if (videoPlayer != null && videoPlayer.TryGetRates(out r))
                    {
                        SetRow(statsList, "state", AppStrings.Get("Stats_State_PreviewActive"));
                        SetRow(statsList, "engine", AppStrings.Get("Stats_Engine_Preview"));
                        SetRow(statsList, "decode", "—");
                        SetRow(statsList, "rx", r.ReceivedFps.ToString("0.0"));
                        SetRow(statsList, "render", r.RenderedFps.ToString("0.0"));
                        SetRow(statsList, "dup", "—");
                        SetRow(statsList, "drop", r.DroppedFps.ToString("0.0"));
                        SetRow(statsList, "proc", r.LastRenderMs.ToString("0.0"));
                        SetRow(statsList, "drift", FormatDrift(r.DriftMs));
                    }
                    else
                    {
                        SetRow(statsList, "state", AppStrings.Get("Stats_State_Inactive"));
                    }
                }

                // While the engine is (re)connecting, the state row says so — that beats
                // "camera active"/"stale" derived from counters that are simply frozen.
                if (connStateRow != null)
                    SetRow(statsList, "state", connStateRow);
            }
            catch
            {
                // Diagnostics only — never let a stats hiccup disturb the UI.
            }
            finally
            {
                // Pair every BeginUpdate with EndUpdate (repaints once, in reverse order).
                statsList.EndUpdate();
                connList.EndUpdate();
            }
        }

        // Last connection state / attempt reflected in the panel overlay, so the overlay
        // (which invalidates the panel) is rewritten only when something actually changed.
        private EngineConnectionState shownConnState = EngineConnectionState.Idle;
        private uint shownConnAttempt;

        // Polls the decode core (producer while the virtual camera runs, else the preview)
        // and surfaces a connection loss to the user: an overlay on the video panel that
        // reads "connection lost — retrying (attempt N)" until frames flow again, then the
        // normal overlay is restored (VCam banner) or hidden (preview shows video again).
        // Returns the text for the stats "state" row while not streaming, or null when the
        // stream is healthy / nothing is running.
        private string UpdateConnectionStatus()
        {
            EngineConnectionStatus cs;
            if (isVCamRunning && virtualCamera != null)
                cs = virtualCamera.GetConnectionStatus();
            else if (isPreviewRunning && videoPlayer != null)
                cs = videoPlayer.GetConnectionStatus();
            else
                cs = new EngineConnectionStatus(); // Idle

            if (cs.State == shownConnState && cs.Attempt == shownConnAttempt)
                return ConnectionStateRowText(cs);

            EngineConnectionState previous = shownConnState;
            shownConnState = cs.State;
            shownConnAttempt = cs.Attempt;

            switch (cs.State)
            {
                case EngineConnectionState.Reconnecting:
                    SetPreviewStatus(string.Format(AppStrings.Get("Conn_Lost_Retrying"), cs.Attempt));
                    break;

                case EngineConnectionState.Connecting:
                    // The very first attempt is covered by the start wait dialog; only
                    // announce it once the engine is visibly retrying.
                    if (cs.Attempt > 1)
                        SetPreviewStatus(string.Format(AppStrings.Get("Conn_Connecting_Attempt"), cs.Attempt));
                    break;

                case EngineConnectionState.Streaming:
                    // Back on line: restore what the panel showed before the loss.
                    if (previous == EngineConnectionState.Reconnecting || previous == EngineConnectionState.Connecting)
                    {
                        if (isVCamRunning)
                            ShowVCamPanel(true); // streaming again: the producer is running
                        else
                            previewStatusLabel.Visible = false;
                    }
                    break;

                default:
                    break; // Idle: the start/stop code owns the overlay
            }

            return ConnectionStateRowText(cs);
        }

        private static string ConnectionStateRowText(EngineConnectionStatus cs)
        {
            switch (cs.State)
            {
                case EngineConnectionState.Reconnecting:
                    return string.Format(AppStrings.Get("Stats_State_Reconnecting"), cs.Attempt);
                case EngineConnectionState.Connecting:
                    return string.Format(AppStrings.Get("Stats_State_Connecting"), cs.Attempt);
                default:
                    return null;
            }
        }



        // Single place that applies every user-facing string from AppStrings (the app's own
        // 4-language resource set), so the form itself is not localized per-culture: the layout
        // lives only in MainForm.resx and just the translations differ. Runs from the ctor after
        // InitializeComponent; the thread UI culture is already set in Program.Main.
        private void ApplyLocalizedTexts()
        {
            Text = AppStrings.Get("App_Title");

            // Menu bar
            fileToolStripMenuItem.Text = AppStrings.Get("Menu_File");
            clearHistoryToolStripMenuItem.Text = AppStrings.Get("Menu_ClearHistory");
            exitToolStripMenuItem.Text = AppStrings.Get("Menu_Exit");
            settingsToolStripMenuItem.Text = AppStrings.Get("Menu_Settings");
            guideToolStripMenuItem.Text = AppStrings.Get("Menu_Guide");
            aboutToolStripMenuItem.Text = AppStrings.Get("Menu_About");

            // Source row + action buttons
            pathLabel.Text = AppStrings.Get("Label_Source");
            label2.Text = AppStrings.Get("Label_Properties");

            if (startVCamButton != null)
                startVCamButton.Text = isVCamRunning ? AppStrings.Get("Button_StopVCam") : AppStrings.Get("Button_StartVCam");

            if (playButton != null)
                playButton.Text = isPreviewRunning ? AppStrings.Get("Button_StopPreview") : AppStrings.Get("Button_StartPreview");

            if (previewStatusLabel != null && string.IsNullOrWhiteSpace(previewStatusLabel.Text))
                previewStatusLabel.Text = AppStrings.Get("Preview_Inactive");

            // Diagnostics side panel: headers and column captions
            connHeader.Text = AppStrings.Get("Header_Connection");
            statsHeader.Text = AppStrings.Get("Header_Stats");
            connPropCol.Text = AppStrings.Get("Col_Property");
            connValueCol.Text = AppStrings.Get("Col_Value");
            statsPropCol.Text = AppStrings.Get("Col_Metric");
            statsValueCol.Text = AppStrings.Get("Col_Value");

            // Diagnostics row labels. These rows are deserialized from the .resx without their
            // Name (the designer drops ListViewItem.Name on serialization) — and Name is the key
            // SetRow uses to find a row, so without this the tables never populate. Set both the
            // lookup Name and the localized label here, in the fixed designer item order.
            ApplyRowLabels(connList, new[] { "container", "transport", "codec", "pixfmt", "resolution", "fps", "bitrate", "cfgTransport", "cfgHw", "cfgTimeout", "cfgReorder", "cfgBuffer", "cfgMaxDelay", "cfgLatency" });
            ApplyRowLabels(statsList, new[] { "state", "engine", "decode", "rx", "render", "dup", "drop", "proc", "drift" });
        }

        // Assigns each ListView row its lookup Name (used by SetRow's Items.Find) and its
        // localized label (SubItems[0]) from AppStrings, matching rows to keys by index.
        private static void ApplyRowLabels(ListView lv, string[] keys)
        {
            for (int i = 0; i < keys.Length && i < lv.Items.Count; i++)
            {
                ListViewItem item = lv.Items[i];
                item.Name = keys[i];
                item.Text = AppStrings.Get("Row_" + keys[i]);
            }
        }

        private void VideoPanel_Resize(object sender, EventArgs e)
        {
            try
            {
                if (videoPlayer != null)
                {
                    videoPlayer.SetWindowHandle(videoPanel);
                }
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine("Error updating video position: " + ex.Message);
            }
        }

        private void InitializeVideoPlayer()
        {
            try
            {
                videoPlayer = new VideoPlayerWrapper();
                videoPlayer.SetWindowHandle(videoPanel);
                previewStatusLabel.Visible = false;
            }
            catch (Exception ex)
            {
                ShowFriendlyError(AppStrings.Get("Preview_Error_Title"), AppStrings.Get("Preview_Error_Start"), ex.Message);
            }
        }

        private void BrowseButton_Click(object sender, EventArgs e)
        {
            using (OpenFileDialog dialog = new OpenFileDialog())
            {
                dialog.Filter = "Video files (*.mp4;*.avi;*.wmv)|*.mp4;*.avi;*.wmv|All files (*.*)|*.*";
                if (dialog.ShowDialog() == DialogResult.OK)
                {
                    pathTextBox.Text = dialog.FileName;
                }
            }
        }

        private async void PlayButton_Click(object sender, EventArgs e)
        {
            // Toggle: a running preview is stopped (and the panel goes black); otherwise the
            // source is validated and the preview started. The button is disabled while the
            // virtual camera runs, so this handler never fires in that state.
            if (isPreviewRunning)
            {
                BeginBusy();
                try
                {
                    await StopPreviewAsync();
                }
                finally
                {
                    EndBusy();
                }
                return;
            }

            if (string.IsNullOrWhiteSpace(pathTextBox.Text))
            {
                ShowFriendlyError(AppStrings.Get("Source_Missing_Title"), AppStrings.Get("Source_SelectPrompt"));
                return;
            }

            BeginBusy();
            try
            {
                // The probe and the RTSP open both run on a worker thread (see the async
                // helpers), so this handler awaits without ever blocking the UI thread.
                SourceProbeResult probe = await ProbeSourceWithTimeoutAsync(pathTextBox.Text);
                if (!probe.Success)
                {
                    ShowFriendlyError(AppStrings.Get("Source_Unavailable_Title"), probe.UserMessage, probe.TechnicalDetails);
                    return;
                }

                ApplyStreamInfo(probe.Streams);
                ApplyConnectionInfo(probe);

                if (await StartPreviewFromPathAsync())
                {
                    savedStartVCamEnabled = true; // applied by EndBusy()
                    RememberSuccessfulUrl(pathTextBox.Text);
                }
            }
            catch (Exception ex)
            {
                ShowFriendlyError(AppStrings.Get("Preview_Error_Title"), AppStrings.Get("Preview_Error_Start"), ex.Message);
            }
            finally
            {
                EndBusy();
            }
        }

        private async void StartVCamButton_Click(object sender, EventArgs e)
        {
            BeginBusy();
            try
            {
                if (!isVCamRunning)
                    await StartVirtualCameraAsync();
                else
                    await StopVirtualCameraAsync();
            }
            catch (Exception ex)
            {
                ShowFriendlyError(AppStrings.Get("VirtualCamera_Error_Title"), AppStrings.Get("VirtualCamera_Error_Message"), ex.Message);

                // Tear the camera down off the UI thread; the object may already be null.
                VirtualCameraWrapper failed = virtualCamera;
                virtualCamera = null;
                await DisposeCameraAsync(failed);

                isVCamRunning = false;
                startVCamButton.Text = AppStrings.Get("Button_StartVCam");
                startVCamButton.BackColor = Color.LightGreen;
            }
            finally
            {
                EndBusy();
            }
        }

        // Result of the off-thread virtual-camera start sequence.
        private enum VCamStartOutcome { Started, RegisterFailed, StartFailed }

        private sealed class VCamStartResult
        {
            public VCamStartOutcome Outcome;
            public VirtualCameraWrapper Camera; // created on the worker thread; owned by the caller
            public bool ProducerStarted;
        }

        // Starts the virtual camera. All the blocking native work — creating the MF virtual
        // camera, Register(), Start() (the Frame Server loads the DLL cross-process), and the
        // FFmpeg producer opening the RTSP source — runs on a worker thread. The camera object
        // is created and driven entirely on that one worker thread (consistent apartment); it is
        // only handed back to the UI thread as a field once fully started.
        private async Task StartVirtualCameraAsync()
        {
            SourceProbeResult probe = await ProbeSourceWithTimeoutAsync(pathTextBox.Text);
            if (!probe.Success)
            {
                ShowFriendlyError(AppStrings.Get("Source_Unavailable_Title"), probe.UserMessage, probe.TechnicalDetails);
                return;
            }

            ApplyStreamInfo(probe.Streams);
            ApplyConnectionInfo(probe);

            VCamConfig config = new VCamConfig();
            config.RtspUrl = pathTextBox.Text ?? string.Empty;
            config.Width = streamInfo.width;
            config.Height = streamInfo.height;
            config.FpsNum = streamInfo.fpsNum;
            config.FpsDen = streamInfo.fpsDen;
            config.Format = streamInfo.subtype;
            config.Overlay = Settings.Current.FrameCounterOverlay ? 1u : 0u;

            // Persistent camera (system lifetime): a later run re-attaches to the one left
            // registered. Only restart it — which interrupts a consumer that has it open —
            // when the config the Frame Server reads at Start() actually changed.
            bool persistent = Settings.Current.PersistentCamera;
            bool removeStale = !persistent && Settings.Current.PersistentCameraRegistered;
            string configKey = PersistentConfigKey(config);
            bool restartPersistent = persistent && Settings.Current.PersistentCameraRegistered
                && configKey != Settings.Current.PersistentCameraConfig;
            if (persistent && !Settings.Current.PersistentCameraRegistered)
            {
                // Recorded before the attempt: even a start that fails or times out may
                // leave the camera registered, and the flag is what lets us remove it later.
                Settings.Current.PersistentCameraRegistered = true;
                Settings.Current.Save();
            }

            Task<VCamStartResult> startTask = Task.Run(delegate ()
            {
                if (removeStale)
                    VirtualCameraWrapper.RemovePersistentCamera();

                VirtualCameraWrapper cam = new VirtualCameraWrapper();
                cam.SetCameraName(VirtualCameraWrapper.CameraName);
                cam.SetPersistent(persistent);
                cam.SetConfig(config);

                // On failure a persistent camera is removed too, rather than left registered
                // in a broken state (Dispose would only detach from it).
                if (!cam.Register())
                {
                    if (persistent) cam.Unregister();
                    return new VCamStartResult { Outcome = VCamStartOutcome.RegisterFailed, Camera = cam };
                }

                if (!cam.Start())
                {
                    if (persistent) cam.Unregister();
                    return new VCamStartResult { Outcome = VCamStartOutcome.StartFailed, Camera = cam };
                }

                if (restartPersistent && !cam.Restart())
                    System.Diagnostics.Debug.WriteLine("Persistent camera restart failed");

                // The Frame Server never opens the RTSP source itself — the app decodes with
                // FFmpeg and streams frames to it. Start the user-space producer now that the
                // camera is running, then stop the preview (they share the single decode core).
                bool producer = cam.StartFfmpegProducer(
                    config.RtspUrl, config.Width, config.Height, config.FpsNum, config.FpsDen);
                videoPlayer.Stop();

                return new VCamStartResult { Outcome = VCamStartOutcome.Started, Camera = cam, ProducerStarted = producer };
            });

            if (RunWaitDialog(AppStrings.Get("Wait_Starting"), StartTimeoutSec, startTask))
            {
                // The start sequence is stuck (Frame Server not answering, RTSP open
                // hanging). Give the UI back; whatever the worker eventually produces is
                // torn down so a late success does not leave a ghost camera registered.
                ShowFriendlyError(
                    AppStrings.Get("Wait_Timeout_Title"),
                    string.Format(AppStrings.Get("Wait_Timeout_Message"), StartTimeoutSec),
                    AppStrings.Get("Wait_Timeout_Start_Details"));
                // A late successful start also stops the existing preview.
                pendingCleanup = startTask.ContinueWith(delegate (Task<VCamStartResult> t)
                {
                    if (t.Status == TaskStatus.RanToCompletion && t.Result != null && t.Result.Camera != null)
                    {
                        try { t.Result.Camera.Dispose(); }
                        catch (Exception ex) { System.Diagnostics.Debug.WriteLine("Late camera dispose failed: " + ex.Message); }
                    }
                });
                return;
            }
            VCamStartResult result = await startTask;

            if (removeStale || (persistent && result.Outcome != VCamStartOutcome.Started))
            {
                Settings.Current.PersistentCameraRegistered = false;
                Settings.Current.PersistentCameraConfig = string.Empty;
                Settings.Current.Save();
            }

            switch (result.Outcome)
            {
                case VCamStartOutcome.RegisterFailed:
                    ShowFriendlyError(
                        AppStrings.Get("VirtualCamera_RegisterFail_Title"),
                        AppStrings.Get("VirtualCamera_RegisterFail_Message"),
                        AppStrings.Get("VirtualCamera_RegisterFail_Details"));
                    await DisposeCameraAsync(result.Camera);
                    return;

                case VCamStartOutcome.StartFailed:
                    ShowFriendlyError(
                        AppStrings.Get("VirtualCamera_StartFail_Title"),
                        AppStrings.Get("VirtualCamera_StartFail_Message"),
                        AppStrings.Get("VirtualCamera_StartFail_Details"));
                    await DisposeCameraAsync(result.Camera);
                    return;
            }

            System.Diagnostics.Debug.WriteLine("Virtual camera registered and started");
            if (!result.ProducerStarted)
                System.Diagnostics.Debug.WriteLine("FFmpeg producer failed to start");

            if (persistent)
            {
                Settings.Current.PersistentCameraRegistered = true;
                Settings.Current.PersistentCameraConfig = configKey;
                Settings.Current.Save();
            }

            virtualCamera = result.Camera;
            RememberSuccessfulUrl(config.RtspUrl);
            ShowVCamPanel(result.ProducerStarted);

            isVCamRunning = true;
            isPreviewRunning = false; // the worker stopped the preview when the producer started
            startVCamButton.Text = AppStrings.Get("Button_StopVCam");
            startVCamButton.BackColor = Color.LightCoral;
            savedStartVCamEnabled = true; // applied by EndBusy()
        }

        // Stops the virtual camera. The producer thread join, the Frame Server teardown, and
        // the preview restart all run on a worker thread so the UI stays responsive.
        private async Task StopVirtualCameraAsync()
        {
            VirtualCameraWrapper cam = virtualCamera;
            virtualCamera = null;

            // A persistent camera stays registered (only the stream stops; consumers see the
            // offline frame) unless the option was turned off meanwhile — then remove it now.
            bool keepRegistered = cam != null && cam.IsPersistent && Settings.Current.PersistentCamera;
            bool removePersistent = cam != null && cam.IsPersistent && !keepRegistered;

            Task stopTask = Task.Run(delegate ()
            {
                try { videoPlayer.Stop(); }
                catch (Exception ex) { System.Diagnostics.Debug.WriteLine("Error stopping preview: " + ex.Message); }

                if (cam != null)
                {
                    cam.StopFfmpegProducer(); // no-op unless the FFmpeg engine was running
                    if (!keepRegistered)
                    {
                        cam.Stop();
                        cam.Unregister();
                    }
                    cam.Dispose(); // persistent + kept: only detaches
                }
            });

            bool stopTimedOut = RunWaitDialog(AppStrings.Get("Wait_Stopping"), StopTimeoutSec, stopTask);
            if (!stopTimedOut)
                await stopTask;
            else
                pendingCleanup = stopTask;

            if (removePersistent && !stopTimedOut)
                ClearPersistentCameraRecord();

            isVCamRunning = false;
            startVCamButton.Text = AppStrings.Get("Button_StartVCam");
            startVCamButton.BackColor = Color.LightGreen;
            savedStartVCamEnabled = true; // applied by EndBusy()

            if (stopTimedOut)
            {
                // Teardown is stuck (Frame Server not releasing the session). The UI moves
                // on as "stopped"; the worker finishes the teardown whenever it can. Don't
                // restart the preview: it would race the still-running stop on videoPlayer.
                isPreviewRunning = false;
                SetPreviewStatus(AppStrings.Get("Preview_Inactive"));
                ShowFriendlyError(
                    AppStrings.Get("Wait_Timeout_Title"),
                    string.Format(AppStrings.Get("Wait_Timeout_Message"), StopTimeoutSec),
                    AppStrings.Get("Wait_Timeout_Stop_Details"));
                return;
            }

            if (!string.IsNullOrEmpty(pathTextBox.Text))
            {
                previewStatusLabel.Visible = false;
                await StartPreviewFromPathAsync();
            }
            else
            {
                isPreviewRunning = false;
                SetPreviewStatus(AppStrings.Get("Preview_Inactive"));
            }

            System.Diagnostics.Debug.WriteLine("Virtual camera stopped");
            MessageBox.Show(
                AppStrings.Get(keepRegistered ? "VirtualCamera_StoppedPersistent" : "VirtualCamera_Stopped"),
                AppStrings.Get("Info_Title"), MessageBoxButtons.OK, MessageBoxIcon.Information);
        }

        // Identifies the config attributes a persistent camera was last started with
        // (Settings.PersistentCameraConfig), to tell whether a re-attach must restart it.
        // The URL is left out: the Frame Server only uses the geometry/fps/overlay and the
        // offline image path (fixed per user; the file itself is re-checked live).
        private static string PersistentConfigKey(VCamConfig config)
        {
            return string.Format(System.Globalization.CultureInfo.InvariantCulture,
                "{0}x{1}@{2}/{3};overlay={4};image={5}",
                config.Width, config.Height, config.FpsNum, config.FpsDen, config.Overlay,
                OfflineImage.TargetPath);
        }

        private static void ClearPersistentCameraRecord()
        {
            Settings.Current.PersistentCameraRegistered = false;
            Settings.Current.PersistentCameraConfig = string.Empty;
            Settings.Current.Save();
        }

        // Removes a camera left registered by an earlier persistent run once the option has
        // been turned off (at startup, and when the settings dialog closes). Only while the
        // camera is idle: a running persistent camera is removed by StopVirtualCameraAsync /
        // OnFormClosed instead.
        private async Task RemoveStalePersistentCameraAsync()
        {
            if (Settings.Current.PersistentCamera || !Settings.Current.PersistentCameraRegistered
                || isVCamRunning || isBusy)
                return;

            BeginBusy();
            try
            {
                bool removed = await Task.Run(() => VirtualCameraWrapper.RemovePersistentCamera());
                System.Diagnostics.Debug.WriteLine("Stale persistent camera removed: " + removed);
                // Cleared even on failure: most likely nothing was left to remove, and
                // retrying on every launch would not help.
                ClearPersistentCameraRecord();
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine("Stale persistent camera removal failed: " + ex.Message);
            }
            finally
            {
                EndBusy();
            }
        }

        // Disposes a virtual-camera instance off the UI thread (Dispose joins the producer
        // decode thread and tears down the cross-process Frame Server session — both blocking).
        private static Task DisposeCameraAsync(VirtualCameraWrapper camera)
        {
            if (camera == null)
                return Task.CompletedTask;
            return Task.Run(delegate () { camera.Dispose(); });
        }

        protected override void OnFormClosed(FormClosedEventArgs e)
        {
            if (statsTimer != null)
            {
                statsTimer.Stop();
                statsTimer.Dispose();
                statsTimer = null;
            }

            if (isVCamRunning && virtualCamera != null)
            {
                try
                {
                    // Persistent: Dispose stops the producer and only detaches, so the camera
                    // stays in Zoom/Teams' list showing the offline frame. Otherwise (or if the
                    // option was turned off while running) remove it as before.
                    if (!(virtualCamera.IsPersistent && Settings.Current.PersistentCamera))
                    {
                        virtualCamera.Stop();
                        virtualCamera.Unregister();
                        if (virtualCamera.IsPersistent)
                            ClearPersistentCameraRecord();
                    }
                    virtualCamera.Dispose();
                }
                catch (Exception ex)
                {
                    System.Diagnostics.Debug.WriteLine("Error disposing virtual camera: " + ex.Message);
                }
            }

            if (videoPlayer != null)
            {
                var player = videoPlayer;
                if (pendingCleanup.IsCompleted)
                    player.Dispose();
                else
                    _ = pendingCleanup.ContinueWith(_ => player.Dispose(), TaskScheduler.Default);
            }

            base.OnFormClosed(e);
        }

        // Outcome of the off-thread preview open sequence (Stop / SetVideoPath / Initialize /
        // Play all block on RTSP I/O, so they run on a worker thread).
        private enum PreviewStartStage { Ok, InitFailed, PlayFailed }

        private sealed class PreviewStartResult
        {
            public PreviewStartStage Stage;
            public StreamInfo[] Streams;
        }

        private async Task<bool> StartPreviewFromPathAsync()
        {
            string path = pathTextBox.Text;
            previewStatusLabel.Visible = false;

            Task<PreviewStartResult> openTask = Task.Run(delegate ()
            {
                videoPlayer.Stop();
                videoPlayer.SetVideoPath(path);

                if (!videoPlayer.Initialize())
                    return new PreviewStartResult { Stage = PreviewStartStage.InitFailed };

                // Read stream info after Initialize but before Play, matching the original order.
                StreamInfo[] infos = videoPlayer.GetStreamInfos();
                if (!videoPlayer.Play())
                    return new PreviewStartResult { Stage = PreviewStartStage.PlayFailed, Streams = infos };

                return new PreviewStartResult { Stage = PreviewStartStage.Ok, Streams = infos };
            });

            if (RunWaitDialog(AppStrings.Get("Wait_Opening"), OpenTimeoutSec, openTask))
            {
                // The open is stuck. Report it and, if the worker does eventually get the
                // preview playing, stop it again — the UI already treats it as not running.
                isPreviewRunning = false;
                SetPreviewStatus(AppStrings.Get("Preview_Inactive"));
                ShowFriendlyError(
                    AppStrings.Get("Wait_Timeout_Title"),
                    string.Format(AppStrings.Get("Wait_Timeout_Message"), OpenTimeoutSec),
                    AppStrings.Get("Wait_Timeout_Open_Details"));
                pendingCleanup = openTask.ContinueWith(delegate (Task<PreviewStartResult> t)
                {
                    if (t.Status == TaskStatus.RanToCompletion && t.Result != null && t.Result.Stage == PreviewStartStage.Ok)
                    {
                        try { videoPlayer.Stop(); }
                        catch (Exception ex) { System.Diagnostics.Debug.WriteLine("Late preview stop failed: " + ex.Message); }
                    }
                });
                return false;
            }
            PreviewStartResult result = await openTask;

            if (result.Stage == PreviewStartStage.InitFailed)
            {
                isPreviewRunning = false;
                ShowFriendlyError(
                    AppStrings.Get("Preview_OpenFail_Title"),
                    AppStrings.Get("Preview_OpenFail_Message"),
                    AppStrings.Get("Preview_OpenFail_Details"));
                return false;
            }

            if (result.Stage == PreviewStartStage.PlayFailed)
            {
                isPreviewRunning = false;
                ShowFriendlyError(
                    AppStrings.Get("Preview_PlayFail_Title"),
                    AppStrings.Get("Preview_PlayFail_Message"),
                    AppStrings.Get("Preview_PlayFail_Details"));
                return false;
            }

            ApplyStreamInfo(result.Streams);
            isPreviewRunning = true;
            return true;
        }

        // Stops a running preview (invoked by the preview button's toggle). The decode thread
        // join runs on a worker thread; afterwards the panel is forced black with the "preview
        // not active" status so no leftover frame lingers on the GDI surface.
        private async Task StopPreviewAsync()
        {
            Task stopTask = Task.Run(delegate ()
            {
                try { videoPlayer.Stop(); }
                catch (Exception ex) { System.Diagnostics.Debug.WriteLine("Error stopping preview: " + ex.Message); }
            });

            bool timedOut = RunWaitDialog(AppStrings.Get("Wait_Stopping"), StopTimeoutSec, stopTask);
            if (!timedOut)
                await stopTask;
            else
                pendingCleanup = stopTask;

            isPreviewRunning = false;
            SetPreviewStatus(AppStrings.Get("Preview_Inactive"));

            if (timedOut)
            {
                ShowFriendlyError(
                    AppStrings.Get("Wait_Timeout_Title"),
                    string.Format(AppStrings.Get("Wait_Timeout_Message"), StopTimeoutSec),
                    AppStrings.Get("Wait_Timeout_Stop_Details"));
            }
        }

        // While the virtual camera runs the panel shows what it is sending (the producer's
        // live view: throttled, paused while minimized), so no overlay covers it. Falls
        // back to the "camera started" banner when there is no producer to show.
        private void ShowVCamPanel(bool producerRunning)
        {
            if (producerRunning && virtualCamera != null)
            {
                virtualCamera.SetLiveViewWindow(videoPanel.Handle);
                previewStatusLabel.Visible = false;
            }
            else
            {
                SetPreviewStatus(AppStrings.Get("Preview_VCamStarted"));
            }
        }

        private void SetPreviewStatus(string message)
        {
            // The FFmpeg preview blits frames straight onto videoPanel's HWND via GDI; once it
            // stops, the last decoded frame stays on the surface. Force the panel to repaint its
            // black background so no leftover preview image shows behind the status text.
            videoPanel.Invalidate();
            videoPanel.Update();

            previewStatusLabel.Text = message;
            previewStatusLabel.Visible = true;
            previewStatusLabel.BringToFront();
        }

        private void ApplyStreamInfo(StreamInfo[] infos)
        {
            if (infos == null || infos.Length == 0)
            {
                return;
            }

            streamInfo = infos[0];
            streamProp_lbl.Text = string.Format(AppStrings.Get("Resolution_Format"), streamInfo.width, streamInfo.height, streamInfo.getFSP());
        }

        private async Task<SourceProbeResult> ProbeSourceWithTimeoutAsync(string path)
        {
            string validationError = ValidateSourcePath(path);
            if (!string.IsNullOrEmpty(validationError))
            {
                return FailProbe(validationError, AppStrings.Get("Probe_Validation_Details"));
            }

            IntPtr previewHandle = videoPanel.Handle; // must be read on the UI thread

            Task<SourceProbeResult> probeTask = Task.Run(delegate () { return ProbeSource(path, previewHandle); });

            // Show the modal wait dialog with an 8 s countdown while the probe runs on its
            // worker. It closes the moment the probe finishes; if the countdown elapses first it
            // reports a timeout and we abandon the probe (which disposes its own `using`
            // VideoPlayerWrapper when it eventually returns, so this is safe).
            bool timedOut = RunWaitDialog(AppStrings.Get("Wait_Connecting"), ProbeTimeoutMs / 1000, probeTask);
            if (timedOut)
            {
                return FailProbe(
                    AppStrings.Get("Probe_Timeout_Message"),
                    string.Format(AppStrings.Get("Probe_Timeout_Details"), ProbeTimeoutMs));
            }

            try
            {
                return await probeTask;
            }
            catch (Exception ex)
            {
                return MapProbeException(ex);
            }
        }

        private SourceProbeResult ProbeSource(string path, IntPtr previewHandle)
        {
            using (VideoPlayerWrapper probePlayer = new VideoPlayerWrapper())
            {
                probePlayer.SetWindowHandle(previewHandle);
                probePlayer.SetVideoPath(path);

                if (!probePlayer.Initialize())
                {
                    return FailProbe(
                        AppStrings.Get("Probe_InitFail_Message"),
                        AppStrings.Get("Probe_InitFail_Details"));
                }

                StreamInfo[] infos = probePlayer.GetStreamInfos();
                if (infos == null || infos.Length == 0)
                {
                    return FailProbe(
                        AppStrings.Get("Probe_NoStreams_Message"),
                        AppStrings.Get("Probe_NoStreams_Details"));
                }

                ConnectionInfo conn;
                bool hasConn = probePlayer.TryGetConnectionInfo(out conn);

                return new SourceProbeResult
                {
                    Success = true,
                    UserMessage = string.Empty,
                    TechnicalDetails = string.Empty,
                    Streams = infos,
                    Connection = conn,
                    HasConnection = hasConn
                };
            }
        }

        private static SourceProbeResult MapProbeException(Exception ex)
        {
            COMException comEx = ex as COMException;
            if (comEx != null)
            {
                return FailProbe(
                    AppStrings.Get("Probe_COM_Message"),
                    string.Format("COM/HRESULT: 0x{0:X8} - {1}", comEx.ErrorCode, comEx.Message));
            }

            SEHException sehEx = ex as SEHException;
            if (sehEx != null)
            {
                return FailProbe(
                    AppStrings.Get("Probe_SEH_Message"),
                    sehEx.Message);
            }

            return FailProbe(
                AppStrings.Get("Probe_Unexpected_Message"),
                ex.Message);
        }

        private static SourceProbeResult FailProbe(string userMessage, string technicalDetails)
        {
            return new SourceProbeResult
            {
                Success = false,
                UserMessage = userMessage,
                TechnicalDetails = technicalDetails,
                Streams = new StreamInfo[0]
            };
        }

        private static string ValidateSourcePath(string path)
        {
            if (string.IsNullOrWhiteSpace(path))
            {
                return AppStrings.Get("Source_SelectPrompt");
            }

            if (File.Exists(path))
            {
                return null;
            }

            Uri uri;
            if (Uri.TryCreate(path, UriKind.Absolute, out uri))
            {
                string scheme = uri.Scheme.ToLowerInvariant();
                if (scheme == "rtsp" || scheme == Uri.UriSchemeHttp || scheme == Uri.UriSchemeHttps)
                {
                    return null;
                }

                if (scheme == Uri.UriSchemeFile)
                {
                    return File.Exists(uri.LocalPath) ? null : AppStrings.Get("Path_FileMissing");
                }
            }

            return AppStrings.Get("Path_Invalid");
        }

        private static void ShowFriendlyError(string title, string message, string technicalDetails = null)
        {
            string fullMessage = message;
            if (!string.IsNullOrWhiteSpace(technicalDetails))
            {
                fullMessage = fullMessage + Environment.NewLine + Environment.NewLine + AppStrings.Get("Tech_Details") + Environment.NewLine + technicalDetails;
            }

            MessageBox.Show(fullMessage, title, MessageBoxButtons.OK, MessageBoxIcon.Warning);
        }

        private void autoStartToolStripMenuItem_Click(object sender, EventArgs e)
        {
            ToolStripMenuItem menuItem = sender as ToolStripMenuItem;

            Settings.Current.AutoStart = menuItem.Checked;
            Settings.Current.Save();
        }

        private void panel1_Paint(object sender, PaintEventArgs e)
        {

        }

        // Fills the source ComboBox with the persisted URL history (most recent first) and
        // sets `current` as the shown text. AutoCompleteSource is ListItems, so the type-ahead
        // draws from these same items — no separate collection to keep in sync.
        private void PopulateUrlHistory(string current)
        {
            pathTextBox.BeginUpdate();
            try
            {
                pathTextBox.Items.Clear();
                foreach (string url in Settings.Current.RecentUrls)
                    pathTextBox.Items.Add(url);
            }
            finally
            {
                pathTextBox.EndUpdate();
            }

            pathTextBox.Text = current;
        }

        // Records a source that just connected successfully: moves it to the front of the
        // history, updates the single "last used" URL, persists, and refreshes the dropdown.
        private void RememberSuccessfulUrl(string url)
        {
            if (string.IsNullOrWhiteSpace(url))
                return;

            Settings.Current.AddRecentUrl(url);
            try { Settings.Current.RtspURL = new Uri(url); }
            catch { /* not a valid Uri (e.g. odd local path) — keep the previous last-used */ }
            Settings.Current.Save();

            PopulateUrlHistory(url);
        }

        // File → Clear address history: empties the persisted URL list and the dropdown,
        // keeping whatever is currently typed. RtspURL (autostart target) is left untouched.
        private void clearHistoryToolStripMenuItem_Click(object sender, EventArgs e)
        {
            Settings.Current.RecentUrls.Clear();
            Settings.Current.Save();
            PopulateUrlHistory(pathTextBox.Text);
        }

        private void MainForm_Load(object sender, EventArgs e)
        {
            Settings.Load();
            // Push the persisted FFmpeg engine options (transport, hardware decode, and
            // the numeric tuning params) into RTCamNative before any connection is opened.
            VirtualCameraWrapper.ApplyEngineSettings();
            // All menu/label/header text is applied from AppStrings in ApplyLocalizedTexts
            // (called from the ctor); the form is no longer localized per-culture.
            string lastUrl = Settings.Current.RtspURL?.ToString() ?? "rtsp://example.io:1234/webcam";
            PopulateUrlHistory(lastUrl);
            // Autostart is handled in MainForm_Shown (after the window is visible) on a
            // background thread, so an unreachable source never blocks the UI thread.
        }

        // Runs after the window is first shown. With AutoStart configured, launch straight into
        // the virtual camera (probe → register → start → FFmpeg producer) so the user only has
        // to open the app and the whole pipeline comes up — the same path as clicking Start VCam.
        // All the blocking native work runs on worker threads and the awaits marshal back to the
        // UI thread, so an unreachable source never blocks the UI thread.
        private async void MainForm_Shown(object sender, EventArgs e)
        {
            await RemoveStalePersistentCameraAsync();

            if (Settings.Current.RtspURL == null || !Settings.Current.AutoStart)
                return;

            string path = pathTextBox.Text;
            if (string.IsNullOrWhiteSpace(path))
                return;

            BeginBusy();
            try
            {
                // StartVirtualCameraAsync probes the source itself and shows a friendly error
                // (and tears down) on probe/register/start failure; this catch is the last-resort
                // guard for anything unexpected, mirroring StartVCamButton_Click.
                await StartVirtualCameraAsync();
            }
            catch (Exception ex)
            {
                ShowFriendlyError(AppStrings.Get("VirtualCamera_Error_Title"), AppStrings.Get("VirtualCamera_Error_Message"), ex.Message);

                VirtualCameraWrapper failed = virtualCamera;
                virtualCamera = null;
                await DisposeCameraAsync(failed);

                isVCamRunning = false;
                isPreviewRunning = false;
                startVCamButton.Text = AppStrings.Get("Button_StartVCam");
                startVCamButton.BackColor = Color.LightGreen;
            }
            finally
            {
                EndBusy();
            }
        }

        private void exitToolStripMenuItem_Click(object sender, EventArgs e)
        {
            this.Close();
        }

        private async void toolStripMenuItem1_Click(object sender, EventArgs e)
        {
            using (SettingsForm langForm = new SettingsForm())
            {
                langForm.ShowDialog(this);
            }
            await RemoveStalePersistentCameraAsync();
        }

        private async void settingsToolStripMenuItem_Click(object sender, EventArgs e)
        {
            using (SettingsForm settingsForm = new SettingsForm())
            {
                settingsForm.ShowDialog(this);
            }
            // Turning "keep the camera registered" off takes effect right away when idle.
            await RemoveStalePersistentCameraAsync();
        }

        private void guideToolStripMenuItem_Click(object sender, EventArgs e)
        {
            using (EngineGuideForm guide = new EngineGuideForm())
            {
                guide.ShowDialog(this);
            }
        }

        private void aboutToolStripMenuItem_Click(object sender, EventArgs e)
        {
            About formAbout = new About();
            formAbout.ShowDialog(this);
        }

        private void MainForm_FormClosing(object sender, FormClosingEventArgs e)
        {
            // Only ask when the user closes the window: Windows shutdown/logoff, Task Manager
            // or Application.Exit must not be blocked by a modal prompt.
            if (e.CloseReason != CloseReason.UserClosing)
                return;

            var result = MessageBox.Show(this, AppStrings.Get("FormClose"), AppStrings.Get("App_Title"),
                             MessageBoxButtons.YesNo,
                             MessageBoxIcon.Question);

            e.Cancel = (result != DialogResult.Yes);
        }
    }
}
