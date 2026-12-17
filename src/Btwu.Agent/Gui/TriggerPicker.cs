using Btwu.Core;

namespace Btwu.Agent;

// Native disabled ListViews ignore BackColor and paint the system control colour.
// Shade only the area that was just repainted, leaving the native checkmarks intact.
sealed class TriggerList : ListView
{
    [System.Runtime.InteropServices.DllImport("user32.dll")]
    static extern bool GetUpdateRect(IntPtr hwnd, out BoundsRect rect, bool erase);

    [System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential)]
    struct BoundsRect { public int Left, Top, Right, Bottom; }

    const int PaintMessage = 0x000F, PrintMessage = 0x0317, PrintClientMessage = 0x0318;
    bool _rendering;

    protected override void WndProc(ref Message m)
    {
        if (m.Msg is not (PaintMessage or PrintMessage or PrintClientMessage) || Enabled ||
            _rendering || SystemInformation.HighContrast)
        {
            base.WndProc(ref m);
            return;
        }

        var area = ClientRectangle;
        if (m.Msg == PaintMessage)
            area = GetUpdateRect(m.HWnd, out var r, false)
                ? Rectangle.FromLTRB(r.Left, r.Top, r.Right, r.Bottom) : Rectangle.Empty;
        _rendering = true;
        try
        {
            base.WndProc(ref m);
            if (area.IsEmpty || !IsHandleCreated) return;
            using var g = m.Msg == PaintMessage ? CreateGraphics() : Graphics.FromHdc(m.WParam);
            using var shade = new SolidBrush(Color.FromArgb(62, 73, 93, 117));
            g.FillRectangle(shade, area);
        }
        finally { _rendering = false; }
    }
}

/// <summary>Shared by the management panel and first-time enrollment.</summary>
static class TriggerPicker
{
    public static CheckBox OneClickOption() => new()
    {
        AutoSize = true,
        Text = "无锁",
        Checked = Paths.OneClick,
        Margin = Ui.Pad(2, 4, 2, 8),
    };

    public static void Configure(ListView list)
    {
        list.View = View.Details;
        list.CheckBoxes = true;
        list.FullRowSelect = true;
        list.ShowItemToolTips = true;
        list.GridLines = true;
        list.EnabledChanged += (_, _) =>
        {
            var muted = !list.Enabled && !SystemInformation.HighContrast;
            list.BackColor = muted ? Color.FromArgb(204, 210, 218) : SystemColors.Window;
            list.ForeColor = muted ? Color.FromArgb(88, 96, 109) : SystemColors.WindowText;
            list.GridLines = !muted;
            if (!list.Enabled) list.SelectedIndices.Clear();
            list.Invalidate(true);
        };
        list.Columns.Add("设备", Ui.Px(285));
        list.Columns.Add("连接方式", Ui.Px(115));
        list.Columns.Add("识别依据", Ui.Px(90));
        list.Columns.Add("状态", Ui.Px(76));
    }

    public static void Populate(ListView list, List<DeviceItem> found)
    {
        var configured = AppConfig.Load().Triggers;
        DeviceInventory.IncludeMissing(found, configured);
        var wanted = configured.Select(t => t.Id).ToHashSet(StringComparer.OrdinalIgnoreCase);
        list.BeginUpdate();
        try
        {
            list.Items.Clear();
            foreach (var device in found)
            {
                var identity = DeviceNodes.IsPeripheral(device.Kind) ? "设备实例" : device.Identity.KindText;
                list.Items.Add(new ListViewItem(new[] { device.Name, device.TypeLabel, identity,
                    device.Connected ? "已连接" : "未连接" })
                {
                    Tag = device,
                    Checked = wanted.Contains(device.Id),
                    ToolTipText = $"{device.Name}\n{device.Id}",
                });
            }
        }
        finally { list.EndUpdate(); }
    }

    public static List<DeviceItem> Selected(ListView list) =>
        list.CheckedItems.Cast<ListViewItem>().Select(item => item.Tag).OfType<DeviceItem>().ToList();

    public static bool Confirm(IWin32Window owner, bool oneClick, List<DeviceItem> devices)
    {
        if (oneClick)
            return Paths.OneClick || Shell.Confirm(owner, "启用无锁？",
                "开启后，任何人都能按键或点击进入当前桌面。\n\n" +
                "全自动提交将关闭。开机和注销后仍需登录。\n\n确认启用？");

        if (devices.Count == 0)
        {
            // Always allow revocation, even if the user has no devices to enroll.
            if (Paths.OneClick) return Shell.Confirm(owner, "关闭无锁？",
                "未选择设备，关闭后仅保留 Windows 登录方式。");
            Shell.Error(owner, "KineWinUnlock", "请选择设备或启用无锁。");
            return false;
        }
        if (!devices.Any(d => DeviceNodes.IsPeripheral(d.Kind))) return true;
        return Shell.Confirm(owner, "确认使用外设解锁？",
            "任一已选设备接入，任何人均可解锁。\n" +
            "接收器常插、显示器待机或扩展坞连接时可能始终有效。" +
            (File.Exists(Paths.AutoSubmitFile) ? "\n当前已启用全自动提交，锁屏后可能立即返回桌面。" : "") +
            "\n\n确认保存？");
    }
}
