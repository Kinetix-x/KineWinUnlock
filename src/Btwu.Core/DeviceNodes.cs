using System.Runtime.InteropServices;
using System.Text;

namespace Btwu.Core;

/// <summary>Exact local PnP instance matching. Never match a product name or VID/PID alone.</summary>
public static class DeviceNodes
{
    const string Library = "cfgmgr32.dll";
    const uint PresentByEnumerator = 0x101;
    const uint Started = 0x8, HasProblem = 0x400;
    const int MaxId = 200;

    [DllImport(Library, CharSet = CharSet.Unicode)]
    static extern uint CM_Get_Device_ID_List_SizeW(out uint length, string enumerator, uint flags);
    [DllImport(Library, CharSet = CharSet.Unicode)]
    static extern uint CM_Get_Device_ID_ListW(string enumerator, [Out] char[] ids, uint length, uint flags);
    [DllImport(Library, CharSet = CharSet.Unicode)]
    static extern uint CM_Locate_DevNodeW(out uint node, string id, uint flags);
    [DllImport(Library)]
    static extern uint CM_Get_DevNode_Status(out uint status, out uint problem, uint node, uint flags);
    [DllImport(Library)]
    static extern uint CM_Get_DevNode_Registry_PropertyW(uint node, uint property, out uint type,
        [Out] byte[] value, ref uint length, uint flags);
    [StructLayout(LayoutKind.Sequential)]
    struct PropertyKey { public Guid Format; public uint Id; }
    [DllImport(Library)]
    static extern uint CM_Get_DevNode_PropertyW(uint node, ref PropertyKey property, out uint type,
        [Out] byte[] value, ref uint length, uint flags);

    public static bool IsPeripheral(string kind) => kind is "Receiver" or "Dock" or "USB" or "Display";

    public static bool Matches(string kind, string id)
    {
        if (string.IsNullOrEmpty(id) || id.Length >= MaxId || id.Contains('\0')) return false;
        if (kind == "Display") return id.StartsWith(@"DISPLAY\", StringComparison.OrdinalIgnoreCase);
        return IsPeripheral(kind) && id.StartsWith(@"USB\VID_", StringComparison.OrdinalIgnoreCase)
            && !id.Contains("&MI_", StringComparison.OrdinalIgnoreCase);
    }

    static bool Active(string id, out uint node) =>
        CM_Locate_DevNodeW(out node, id, 0) == 0 &&
        CM_Get_DevNode_Status(out var status, out _, node, 0) == 0 &&
        (status & (Started | HasProblem)) == Started;

    public static bool Connected(string kind, string id) => Matches(kind, id) && Active(id, out _);

    static string Property(uint node, uint key)
    {
        var buffer = new byte[1024];
        uint size = (uint)buffer.Length;
        var busName = new PropertyKey { Format = new("540b947e-8b40-45bc-a8a2-6a0b894cbda2"), Id = 4 };
        var rc = key == 0
            ? CM_Get_DevNode_PropertyW(node, ref busName, out _, buffer, ref size, 0)
            : CM_Get_DevNode_Registry_PropertyW(node, key, out _, buffer, ref size, 0);
        return rc == 0 ? Encoding.Unicode.GetString(buffer, 0, (int)size).TrimEnd('\0').Trim() : "";
    }

    public static IEnumerable<string> PresentIds(string enumerator)
    {
        for (int attempt = 0; attempt < 3; attempt++)
        {
            if (CM_Get_Device_ID_List_SizeW(out var size, enumerator, PresentByEnumerator) != 0 ||
                size is 0 or > 1_000_000) break;
            var ids = new char[size];
            if (CM_Get_Device_ID_ListW(enumerator, ids, size, PresentByEnumerator) == 0)
                return new string(ids).Split('\0', StringSplitOptions.RemoveEmptyEntries);
        }
        return [];
    }

    public static IEnumerable<(string Id, string Kind, string Name)> UsbDevices()
    {
        foreach (var id in PresentIds("USB"))
        {
            if (!Matches("USB", id) || !Active(id, out var node)) continue;
            // Bind the USB parent, never each individual interface of a composite receiver.
            var caps = new byte[4];
            uint size = 4;
            if (CM_Get_DevNode_Registry_PropertyW(node, 0x10, out _, caps, ref size, 0) != 0 ||
                (BitConverter.ToUInt32(caps) & 4) == 0) continue; // CM_DEVCAP_REMOVABLE
            var name = Property(node, 0);
            if (name.Length == 0) name = Property(node, 13);
            if (name.Length == 0) name = Property(node, 1);
            if (name.Length == 0) name = "USB";
            var service = Property(node, 5);
            var kind = ClassifyUsb(name, service);
            var port = Property(node, 14);
            yield return (id, kind, port.Length == 0 ? name : $"{name} · {port}");
        }
    }

    public static string ClassifyUsb(string name, string service)
    {
        var text = name.ToLowerInvariant();
        if (service.StartsWith("USBHUB", StringComparison.OrdinalIgnoreCase) ||
            text.Contains("dock") || text.Contains("扩展坞")) return "Dock";
        if (text.Contains("receiver") || text.Contains("接收器") || text.Contains("dongle") ||
            text.Contains("2.4g") || text.Contains("2.4 ghz")) return "Receiver";
        return "USB";
    }

    // CM_NOTIFY_FILTER's largest union member is WCHAR InstanceId[MAX_DEVICE_ID_LEN].
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct Filter
    {
        public uint Size, Flags, Type, Reserved;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = MaxId)] public string Instance;
    }

    delegate uint Callback(nint handle, nint context, uint action, nint data, uint length);
    [DllImport(Library)]
    static extern uint CM_Register_Notification(ref Filter filter, nint context, Callback callback, out nint handle);
    [DllImport(Library)]
    static extern uint CM_Unregister_Notification(nint handle);

    sealed class Subscription : IDisposable
    {
        readonly Callback _callback;
        nint _handle;

        public bool Registered => _handle != 0;

        public Subscription(string id, Action wake)
        {
            _callback = (_, _, _, _, _) => { wake(); return 0; };
            var filter = new Filter { Size = (uint)Marshal.SizeOf<Filter>(), Type = 2, Instance = id };
            var rc = CM_Register_Notification(ref filter, 0, _callback, out var handle);
            if (rc == 0) _handle = handle;
            else Log.Warn($"PnP notification unavailable ({rc}), using polling");
        }

        public void Dispose()
        {
            if (_handle != 0) CM_Unregister_Notification(_handle);
            _handle = 0;
            GC.KeepAlive(_callback);
        }
    }

    public static IDisposable? Watch(string kind, string id, Action wake)
    {
        if (!Matches(kind, id)) return null;
        var subscription = new Subscription(id, wake);
        return subscription.Registered ? subscription : null;
    }
}
