using System.Globalization;
using Btwu.Core;

namespace Btwu.Agent;

/// <summary>
/// The management window: one page, no tabs, in the order a person actually needs things.
///
/// <b>This is a release build and it is deliberately small.</b> The page shows the current state and
/// offers exactly eight things: the presence verdict, which devices count as the key, the account
/// password, pause/enable, install/update, and diagnostics. Text appears
/// only where the value beside it is not self-explanatory; everything else lives in the README and in
/// the package's 使用说明.txt.
///
/// What reads state does so through <see cref="Btwu.Core"/> in this process. What changes state that
/// needs elevation goes through a child process (see <see cref="Host"/> and <see cref="Scripts"/>),
/// because a process cannot raise its own token.
///
/// <b>Layout rules for anyone editing this file</b> (all were real bugs; see docs/技术说明.md 第 6 节): sizes come
/// from content - containers <c>AutoSize</c>, buttons <c>AutoSize</c>, and the page is a
/// <see cref="TableLayoutPanel"/> with AutoSize rows around one 100% content row; the numbers that
/// remain are design pixels and go through <see cref="Ui.Px"/>; never stack <c>Dock=Fill</c> under
/// <c>Dock=Top</c>/<c>Dock=Bottom</c>.
/// </summary>
sealed class MainForm : Form
{
    // ------------------------------------------------------------------- header
    Label _banner = new();

    // ----------------------------------------------------------------- settings
    TriggerList _devices = new();
    readonly CheckBox _oneClick = TriggerPicker.OneClickOption();
    bool _loading;

    // -------------------------------------------------------------------- tools
    Button _installButton = new();
    Button _pauseButton = new();
    Button _enrollButton = new();
    Button _deleteButton = new();
    static bool Installed => File.Exists(Path.Combine(Host.InstallDirectory, "KineWinUnlock.exe"))
                          || File.Exists(Path.Combine(Host.InstallDirectory, "btwu.exe"));

    /// <summary>Kept for the lifetime of the window: GDI+ reads from it after the first paint.</summary>
    MemoryStream? _qrStream;

    ToolStripStatusLabel _statusText = new();
    readonly System.Windows.Forms.Timer _poll_timer = new() { Interval = 3000 };

    public MainForm()
    {
        Text = "KineWinUnlock";
        Icon = StatusView.AppIcon;

        // Scaling is done by hand through Ui.Px, so the built-in auto-scale stays out of the way -
        // if it ever decided to fire, every number would be doubled twice.
        AutoScaleMode = AutoScaleMode.None;

        StartPosition = FormStartPosition.CenterScreen;
        MinimumSize = new Size(Ui.Px(520), Ui.Px(420));
        // Narrower than the tabbed version (which had a device list plus six pages of room to fill) and
        // tall enough that the single column fits without scrolling on a normal desktop. FitToScreen
        // clamps it on a smaller one, and the page scrolls from there.
        Size = new Size(Ui.Px(700), Ui.Px(740));
        Font = new Font("Microsoft YaHei UI", 9f);

        // One page, no TabControl: the whole window is a header band and a scrolling column, with the
        // status bar as the last row. See §8.7 - stacking Dock=Fill under Dock=Top/Dock=Bottom is what
        // let the header cover the first line of content once.
        _banner = new Label
        {
            AutoSize = true,
            TextAlign = ContentAlignment.MiddleLeft,
            Padding = Ui.Pad(12, 8, 12, 8),
            Font = new Font("Microsoft YaHei UI", 11f, FontStyle.Bold),
            BackColor = SystemColors.ControlLight,
            Text = UnlockStatus.Attention.Header(),
        };
        var content = Ui.Stack();
        // 顺序 = 第一次用这个工具时该做的事的顺序：先装，再选设备，再录口令。
        // 「安装」放在最上面，是为了让第一次打开的人按直觉从上往下走一遍就能用起来。
        Ui.Add(content, BuildInstallSection());
        Ui.Add(content, BuildDeviceSection());
        Ui.Add(content, BuildCredentialSection());
        Ui.Add(content, BuildDiagnosticsSection());
        Ui.Add(content, BuildAboutSection());

        var host = new Panel { AutoScroll = true };
        host.Controls.Add(content);

        var errors = new StatusStrip();
        _statusText.Spring = true;
        _statusText.TextAlign = ContentAlignment.MiddleLeft;
        errors.Items.Add(_statusText);
        errors.Visible = false;
        _statusText.TextChanged += (_, _) => errors.Visible = !string.IsNullOrEmpty(_statusText.Text);

        var root = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 1 };
        root.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));      // header
        root.RowStyles.Add(new RowStyle(SizeType.Percent, 100));  // content
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));      // status bar
        root.RowCount = 3;
        _banner.Dock = DockStyle.Fill;
        host.Dock = DockStyle.Fill;
        errors.Dock = DockStyle.Fill;
        root.Controls.Add(_banner, 0, 0);
        root.Controls.Add(host, 0, 1);
        root.Controls.Add(errors, 0, 2);

        Controls.Add(root);

        _poll_timer.Tick += (_, _) => RefreshStatus();
        Shown += (_, _) =>
        {
            Ui.FitToScreen(this);
            LoadSettings();
            RefreshStatus();
            _ = LoadDevicesAsync();
            _poll_timer.Start();
        };
    }

    // ==================================================================== sections

    Control BuildDeviceSection()
    {
        TriggerPicker.Configure(_devices);
        var refresh = Ui.Action("刷新设备", () => _ = LoadDevicesAsync());
        refresh.Enabled = !_oneClick.Checked;
        _oneClick.CheckedChanged += (_, _) =>
        {
            refresh.Enabled = !_oneClick.Checked;
            _devices.Enabled = !_oneClick.Checked && !_loading;
        };
        var children = Ui.Stack();
        Ui.Add(children, _oneClick);
        Ui.Add(children, Ui.Fixed(_devices, 185));
        Ui.Add(children, Ui.ButtonRow(
            refresh,
            Ui.Action("保存", SaveSettings)));

        return Ui.Section("解锁方式", children);
    }

    Control BuildCredentialSection()
    {
        var children = Ui.Stack();
        _enrollButton = Ui.Action("录入口令", EnrollElevated);
        _deleteButton = Ui.Action("删除口令", DeleteCredential);
        Ui.Add(children, Ui.ButtonRow(_enrollButton, _deleteButton));
        return Ui.Section("账户口令", children);
    }

    Control BuildInstallSection()
    {
        _installButton = Ui.Action("安装", InstallOrUpdate);
        _pauseButton = Ui.Action("暂停解锁", () => SetEnabled(!File.Exists(Paths.DisableCpFile)));
        var children = Ui.Stack();
        Ui.Add(children, Ui.ButtonRow(_installButton, _pauseButton));
        return Ui.Section("管理", children);
    }

    Control BuildAboutSection()
    {
        var text = new Label
        {
            AutoSize = true,
            Margin = Ui.Pad(12, 6, 0, 0),
            Text = "酷安 @Kinetix_x\n支付宝支持作者",
        };

        var row = new FlowLayoutPanel
        {
            AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink,
            WrapContents = false,
            Margin = Ui.Pad(0, 2, 0, 0),
        };

        var qr = MakeQrCode();
        if (qr is not null) row.Controls.Add(qr);
        row.Controls.Add(text);

        var children = Ui.Stack();
        Ui.Add(children, row);
        return Ui.Section("关于", children);
    }

    PictureBox? MakeQrCode()
    {
        try
        {
            var assembly = typeof(MainForm).Assembly;
            var name = assembly.GetManifestResourceNames()
                .FirstOrDefault(n => n.EndsWith("alipay.jpg", StringComparison.OrdinalIgnoreCase));
            if (name is null)
            {
                Log.Warn("donation QR is missing from the assembly");
                return null;
            }

            using var raw = assembly.GetManifestResourceStream(name);
            if (raw is null) return null;

            // The stream has to OUTLIVE the Image: GDI+ decodes lazily and reads from it on later
            // paints, so a `using` here would blow up with "parameter is not valid" on the next
            // redraw. Keeping the MemoryStream in a field is the cheap way to guarantee that.
            _qrStream = new MemoryStream();
            raw.CopyTo(_qrStream);
            _qrStream.Position = 0;

            var size = Ui.Px(110);
            return new PictureBox
            {
                Image = Image.FromStream(_qrStream),
                Size = new Size(size, size),
                SizeMode = PictureBoxSizeMode.Zoom,
                Margin = Ui.Pad(0, 0, 0, 0),
            };
        }
        catch (Exception ex)
        {
            // A missing QR is not worth failing a release over.
            Log.Warn($"cannot load the donation QR: {ex.Message}");
            return null;
        }
    }

    Control BuildDiagnosticsSection()
    {
        var children = Ui.Stack();
        Ui.Add(children, Ui.ButtonRow(
            Ui.Action("运行自检", () => RunJob("doctor", Array.Empty<string>(), true,
                "运行自检",
                "检查安装、权限和设备状态。")),
            Ui.Action("验证口令", () => RunJob("verify", new[] { "--compare" }, elevated: true,
                "验证保管的口令",
                "通过 Windows 验证已保存的口令。")),
            Ui.Action("复制诊断信息", CopyDiagnostics),
            Ui.Action("打开数据目录", Shell.OpenDataDirectory)));

        return Ui.Section("诊断", children);
    }

    // ====================================================================== state

    void RefreshStatus()
    {
        try
        {
            var cfg = AppConfig.Load();
            var installed = Installed;
            var credentialExists = CredentialStore.Exists;
            var disabled = File.Exists(Paths.DisableCpFile);
            var status = StatusView.Read(cfg, installed, Registration.IsRegistered, credentialExists, disabled);
            _banner.Text = status.Header();
            _banner.BackColor = status.Background();

            _installButton.Text = !installed ? "安装" : Host.RunningFromInstallDirectory ? "修复" : "更新";
            _pauseButton.Enabled = installed || disabled;
            _pauseButton.Text = disabled ? "启用解锁" : "暂停解锁";
            _enrollButton.Text = credentialExists ? "更新口令" : "录入口令";
            _deleteButton.Enabled = credentialExists;
        }
        catch (Exception ex)
        {
            // A status view that throws is worse than one that is momentarily wrong.
            _banner.Text = UnlockStatus.Attention.Header();
            _banner.BackColor = UnlockStatus.Attention.Background();
            _statusText.Text = $"读取失败：{ex.Message}";
        }
    }

    static string LocalTime(long ticks) => ticks <= 0
        ? "-"
        : new DateTime(ticks, DateTimeKind.Utc).ToLocalTime().ToString("HH:mm:ss", CultureInfo.InvariantCulture);

    async Task LoadDevicesAsync()
    {
        if (_loading) return;
        _loading = true;
        _devices.Enabled = false;
        const string loading = "正在读取设备…";
        _statusText.Text = loading;
        try
        {
            var found = await Task.Run(DeviceInventory.ListAsync);
            if (IsDisposed) return;
            TriggerPicker.Populate(_devices, found);
            if (_statusText.Text == loading) _statusText.Text = "";
        }
        catch (Exception ex) { _statusText.Text = $"读取设备失败：{ex.Message}"; }
        finally
        {
            _loading = false;
            if (!IsDisposed) _devices.Enabled = !_oneClick.Checked;
        }
    }

    void SaveSettings()
    {
        if (_loading && !_oneClick.Checked)
        {
            _statusText.Text = "读取完成后请重新保存。";
            return;
        }
        var selected = TriggerPicker.Selected(_devices);
        if (!TriggerPicker.Confirm(this, _oneClick.Checked, selected)) return;
        try
        {
            var sid = _oneClick.Checked ? Program.ResolveInteractiveUserSid() : "";
            if (_oneClick.Checked && !Program.IsAccountSid(sid))
                throw new InvalidOperationException("无法确认当前桌面所属的账户 SID。");
            var cfg = AppConfig.Load();
            if (!_oneClick.Checked) cfg.Triggers = selected.Select(TriggerDevice.From).ToList();

            if (!_oneClick.Checked) cfg.RequiredHidKind = "Any";
            cfg.LockOnAbsence = false;
            cfg.AutoUnlock = true;
            cfg.Save();
            Paths.SetOneClick(_oneClick.Checked, sid);
        }
        catch (Exception ex)
        {
            Shell.Error(this, "KineWinUnlock", $"保存失败：{ex.Message}");
            return;
        }

        RefreshStatus();

        // Saving without restarting is the one thing that makes this window lie: the agent reads
        // config.json exactly once, at startup. So the save does the restart too, and reports it in
        // the status bar instead of asking.
        var (ok, message) = AgentControl.Exists
            ? AgentControl.Restart()
            : (false, "请先安装后台任务。");
        _statusText.Text = ok ? "已保存" : $"已保存，但重启失败：{message}";

        if (!ok && Shell.Confirm(this, "需要管理员", message + "\n\n要以管理员身份重试一次吗？（会弹出 UAC）"))
            RunJob("agent-restart", Array.Empty<string>(), elevated: true,
                "重启后台", "应用新设置。");
    }

    // ================================================================ credential

    async void EnrollElevated()
    {
        var logPath = Host.NewLogPath("enroll");
        var command = $"--enroll-gui --log {Host.Quote(logPath)}";

        var process = Host.Start(command, elevated: true, out var error);
        if (process is null)
        {
            Shell.Error(this, "KineWinUnlock", error ?? "无法启动录入对话框。");
            return;
        }

        _statusText.Text = "正在录入口令…";
        UseWaitCursor = true;
        Enabled = false;

        // Watch for either signal: the exit code of a runas child is not dependable through
        // ShellExecute, and the dialog writes its own completion marker into the transcript.
        await Task.Run(() =>
        {
            for (var i = 0; i < 1800; i++)
            {
                try
                {
                    if (process.WaitForExit(500)) return;
                }
                catch
                {
                    return;
                }

                if (TranscriptHasMarker(logPath)) return;
            }
        });

        process.Dispose();
        Enabled = true;
        UseWaitCursor = false;

        LoadSettings();
        RefreshStatus();
        await LoadDevicesAsync();
    }

    static bool TranscriptHasMarker(string path)
    {
        try
        {
            if (!File.Exists(path)) return false;
            using var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            using var reader = new StreamReader(stream);
            return reader.ReadToEnd().Contains(GuiEntry.JobDonePrefix);
        }
        catch
        {
            return false;
        }
    }

    void DeleteCredential()
    {
        if (!CredentialStore.Exists)
        {
            Shell.Info(this, "KineWinUnlock", "未保存口令。");
            return;
        }
        if (!Shell.Confirm(this, "删除保管的口令",
                "删除后无法免密解锁，设备设置将保留。确定删除？"))
            return;

        RunJob("delete-credential", Array.Empty<string>(), elevated: true,
            "删除保管的口令", "移除已保存的账户口令。");

        RefreshStatus();
    }

    // ============================================================ pause / enable

    /// <summary>
    /// Pause and resume the whole feature: the marker file is read by the DLL itself, so the lock
    /// screen is back to Windows' own the moment it exists - no agent, no elevation, no unlock/logout.
    ///
    /// This used to be two separate things (a timed "don't lock when I leave" pause, and this kill
    /// switch). With lock-on-absence off - this build is unlock-only - a lock suppression has nothing
    /// left to suppress, so the pair collapsed into one button each.
    /// </summary>
    void SetEnabled(bool paused)
    {
        try
        {
            if (paused)
            {
                Directory.CreateDirectory(Paths.DataDir);
                File.WriteAllText(Paths.DisableCpFile, "");
            }
            else if (File.Exists(Paths.DisableCpFile))
            {
                File.Delete(Paths.DisableCpFile);
            }
        }
        catch (Exception ex)
        {
            Shell.Error(this, "KineWinUnlock", ex.Message);
            return;
        }

        RefreshStatus();
    }

    // ====================================================================== install

    void InstallOrUpdate()
    {
        var installed = Installed;

        // 顺序是「先录口令、再安装」：先有口令，装完就能直接用。第一次安装把两步合成**一次授权** ——
        // 面板把 --enroll-first 交给那个已经提权的作业进程，由它在同一个令牌下先弹录入对话框，
        // 再跑安装脚本。否则首次要连着弹两次 UAC，第二次会让人以为第一次没生效。
        var args = new List<string> { "--keep-pid", Environment.ProcessId.ToString(CultureInfo.InvariantCulture) };
        if (!installed && !CredentialStore.Exists)
        {
            if (!Shell.Confirm(this, "先录入口令",
                    "首次安装需录入 Windows 账户口令。继续？"))
                return;
            args.Add("--enroll-first");
        }

        var description = "安装登录组件并设置开机自启。";
        if (Host.RunningFromInstallDirectory)
            description = "修复注册和自启设置。";

        RunJob("install", args.ToArray(), elevated: true,
            _installButton.Text + " KineWinUnlock", description);

        LoadSettings();
        _ = LoadDevicesAsync();
        RefreshStatus();
    }

    // ================================================================ diagnostics

    /// <summary>Everything a support conversation would ask for, on the clipboard in one shot.</summary>
    void CopyDiagnostics()
    {
        var text = new System.Text.StringBuilder();
        var area = Screen.FromControl(this).WorkingArea;
        text.AppendLine("=== KineWinUnlock 诊断快照 ===");
        text.AppendLine($"时间:       {DateTime.Now:yyyy-MM-dd HH:mm:ss}");
        text.AppendLine($"版本目录:   {AppContext.BaseDirectory}");
        text.AppendLine($"安装目录:   {Host.InstallDirectory}（{(Installed ? "已安装" : "不存在")}）");
        text.AppendLine($"数据目录:   {Paths.DataDir}");
        text.AppendLine($"权限:       {(Registration.IsElevated ? "管理员" : "普通用户")} / {Environment.UserName}");
        text.AppendLine($"系统:       {Environment.OSVersion} / {System.Runtime.InteropServices.RuntimeInformation.OSArchitecture}");
        text.AppendLine($"显示:       DPI {DeviceDpi}（缩放 {Ui.Scale * 100:F0}%）；窗口 {Width}x{Height}；工作区 {area.Width}x{area.Height}");
        text.AppendLine();

        var cfg = AppConfig.Load();
        text.AppendLine($"凭据提供程序: {(Registration.IsRegistered ? "已注册" : "未注册")}");
        text.AppendLine($"  DLL:        {Registration.RegisteredDllPath ?? "-"}");
        text.AppendLine($"  Threading:  {Registration.RegisteredThreadingModel ?? "-"}");
        text.AppendLine($"  CLSID 已列入 Winlogon: {Registration.IsListedWithWinlogon}");
        text.AppendLine($"保管口令:     {(CredentialStore.Exists ? "存在" : "不存在")}"
                        + (CredentialStore.ExistsButUnreadable() ? "（当前权限读不到）" : ""));
        text.AppendLine($"解锁方式:     {(Paths.OneClick ? "无锁" : File.Exists(Paths.AutoSubmitFile) ? "全自动" : "按键解锁")}");
        text.AppendLine($"应急开关:     {(File.Exists(Paths.DisableCpFile) ? "已停用凭据提供程序" : "正常")}");
        text.AppendLine();
        text.AppendLine($"触发设备 ({cfg.Triggers.Count}):");
        foreach (var trigger in cfg.Triggers)
            text.AppendLine($"  - {trigger.Name} | {trigger.Kind} | {trigger.HidClass} | {trigger.Id}");
        text.AppendLine($"身份闸门:     {cfg.RequiredHidKind}");
        text.AppendLine($"账户:         {cfg.UserName} @ {cfg.Domain}");
        text.AppendLine($"行为:         lockOnAbsence={cfg.LockOnAbsence} autoUnlock={cfg.AutoUnlock} "
                        + $"requireSeen={cfg.RequireSeenPresentBeforeLocking}");
        text.AppendLine($"时序:         grace={cfg.GraceSeconds}s startupGrace={cfg.StartupGraceSeconds}s "
                        + $"unlockWindow={cfg.UnlockWindowSeconds}s heartbeat={cfg.HeartbeatMilliseconds}ms poll={cfg.PollSeconds}s");
        text.AppendLine();
        text.AppendLine($"计划任务 {AgentControl.TaskName}: {(AgentControl.Exists ? "存在" : "不存在")}");
        text.AppendLine();

        if (PresenceChannel.TryRead(out var snapshot))
        {
            var age = DateTime.UtcNow - new DateTime(snapshot.HeartbeatTicks, DateTimeKind.Utc);
            text.AppendLine("presence.dat:");
            text.AppendLine($"  present={snapshot.Present} autoUnlock={snapshot.AutoUnlock} "
                            + $"unlockWindow={snapshot.UnlockWindowSeconds} 心跳在 {age.TotalSeconds:F1}s 前");
            var (unlock, reason) = PresenceChannel.Evaluate(snapshot, DateTime.UtcNow);
            text.AppendLine($"  判定: {(unlock ? "会解锁" : "不会解锁")} —— {reason}");
        }
        else
        {
            text.AppendLine("presence.dat: 不存在或无法解析（agent 没在运行）");
        }

        var cooldown = PresenceChannel.ReadUnlockCooldownUntil() - DateTime.UtcNow.Ticks;
        text.AppendLine($"解锁静默期:   {(cooldown > 0 ? $"{cooldown / TimeSpan.TicksPerSecond}s" : "无")}");
        text.AppendLine();
        text.AppendLine("--- agent.log 尾部 40 行 ---");
        text.AppendLine(Tail(Paths.LogFile, 40));
        text.AppendLine("--- credprov.log 尾部 20 行 ---");
        text.AppendLine(Tail(Paths.CredProvLogFile, 20));

        try
        {
            Clipboard.SetText(text.ToString());
            Shell.Info(this, "KineWinUnlock", "诊断快照已复制到剪贴板。");
        }
        catch (Exception ex)
        {
            Shell.Error(this, "KineWinUnlock", $"复制失败：{ex.Message}");
        }
    }

    static string Tail(string path, int lines)
    {
        try
        {
            if (!File.Exists(path)) return "(没有这个文件)";
            using var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            using var reader = new StreamReader(stream);
            var all = reader.ReadToEnd().Split('\n');
            var take = all.Skip(Math.Max(0, all.Length - lines));
            return string.Join("\n", take).TrimEnd();
        }
        catch (Exception ex)
        {
            return $"(读不到: {ex.Message})";
        }
    }

    // ===================================================================== plumbing

    void LoadSettings()
    {
        _oneClick.Checked = Paths.OneClick;
    }

    /// <summary>
    /// Runs one <c>btwu</c> verb in a child process and streams its transcript. Always a child
    /// process, even for verbs that would work in-process: the transcript mechanism is the only thing
    /// that behaves the same elevated and unelevated, and a diagnostic that behaves differently
    /// depending on how it was started is a diagnostic you cannot trust.
    /// </summary>
    JobResult RunJob(string verb, string[] options, bool elevated, string title, string description)
    {
        var logPath = Host.NewLogPath(verb);
        var arguments = new List<string> { "--job", verb, "--log", logPath };
        arguments.AddRange(options);

        var line = string.Join(' ', arguments.Select(Host.Quote));
        var result = JobDialog.Show(this, title, description, logPath, () =>
        {
            var process = Host.Start(line, elevated, out var error);
            return (process, error);
        });

        RefreshStatus();
        _statusText.Text = $"{title}：{result.Describe()}";
        return result;
    }

    protected override void OnFormClosed(FormClosedEventArgs e)
    {
        _poll_timer.Stop();
        _poll_timer.Dispose();
        base.OnFormClosed(e);
    }
}
