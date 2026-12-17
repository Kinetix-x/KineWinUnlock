using Windows.Devices.Bluetooth;
using Windows.Devices.Enumeration;
using Windows.Devices.Display;

namespace Btwu.Core;

public sealed record DeviceItem(string Name, string Id, string Kind, bool Connected, DeviceIdentity Identity)
{
    public string TypeLabel => Kind switch
    {
        "Display" => "外接显示器",
        "Dock" => "扩展坞 / Hub",
        "Receiver" => "USB 接收器",
        "USB" => "USB 外设",
        "BLE" => "蓝牙 LE",
        "Classic" => "经典蓝牙",
        _ => Kind,
    };

    public static DeviceItem Peripheral(string name, string id, string kind) =>
        new(name, id, kind, true, new DeviceIdentity("", false, false, HidKind.None,
            null, null, "按 Windows 设备实例匹配，连接状态只代表硬件接入"));

    public string ToLine(int index)
    {
        var cls = Identity.KindText;
        var flag = Identity.Kind switch
        {
            HidKind.Keyboard => " *",   // usable as a trigger with the default gate
            HidKind.None => "  ",
            _ => " ~",                  // HID, but not a keyboard
        };
        return $"[{index,2}] {(Connected ? "connected   " : "disconnected")} {TypeLabel,-10} {cls,-8}{flag} {Name}";
    }
}

public static class DeviceInventory
{
    public static async Task<List<DeviceItem>> ListAsync()
    {
        var result = new List<DeviceItem>();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var (id, kind, name) in DeviceNodes.UsbDevices())
            if (seen.Add(id)) result.Add(DeviceItem.Peripheral(name, id, kind));

        foreach (var id in DeviceNodes.PresentIds("DISPLAY"))
        {
            if (!DeviceNodes.Connected("Display", id) || !seen.Add(id)) continue;
            try
            {
                var display = await DisplayMonitor.FromIdAsync(id);
                if (display?.ConnectionKind != DisplayMonitorConnectionKind.Wired) continue;
                var name = string.IsNullOrWhiteSpace(display.DisplayName) ? id.Split('\\')[1] : display.DisplayName;
                result.Add(DeviceItem.Peripheral(name, id, "Display"));
            }
            catch (Exception ex) { Log.Warn($"display unavailable: {ex.Message}"); }
        }

        // Bluetooth can be unavailable on desktops that only use USB triggers.
        foreach (var info in await PairedAsync(true))
        {
            if (!seen.Add(info.Id)) continue;
            var status = BluetoothConnectionStatus.Disconnected;
            try
            {
                var dev = await BluetoothLEDevice.FromIdAsync(info.Id);
                if (dev is not null)
                {
                    status = dev.ConnectionStatus;
                    dev.Dispose();
                }
            }
            catch (Exception ex) { Log.Warn($"probe {info.Name} failed: {ex.Message}"); }
            result.Add(new DeviceItem(info.Name, info.Id, "BLE", status == BluetoothConnectionStatus.Connected,
                                      HidGate.Probe(info.Id)));
        }

        foreach (var info in await PairedAsync(false))
        {
            if (!seen.Add(info.Id)) continue;
            var status = BluetoothConnectionStatus.Disconnected;
            try
            {
                var dev = await BluetoothDevice.FromIdAsync(info.Id);
                if (dev is not null)
                {
                    status = dev.ConnectionStatus;
                    dev.Dispose();
                }
            }
            catch (Exception ex) { Log.Warn($"probe {info.Name} failed: {ex.Message}"); }
            result.Add(new DeviceItem(info.Name, info.Id, "Classic", status == BluetoothConnectionStatus.Connected,
                                      HidGate.Probe(info.Id)));
        }

        return result.OrderByDescending(d => d.Connected).ThenBy(d => d.Name, StringComparer.CurrentCulture).ToList();
    }

    static async Task<IEnumerable<DeviceInformation>> PairedAsync(bool ble)
    {
        try
        {
            return await DeviceInformation.FindAllAsync(ble
                ? BluetoothLEDevice.GetDeviceSelectorFromPairingState(true)
                : BluetoothDevice.GetDeviceSelectorFromPairingState(true));
        }
        catch (Exception ex)
        {
            Log.Warn($"Bluetooth enumeration failed: {ex.Message}");
            return [];
        }
    }

    // Preserve selected devices while disconnected, including during re-enrollment.
    public static void IncludeMissing(List<DeviceItem> items, IEnumerable<TriggerDevice> triggers)
    {
        var ids = items.Select(d => d.Id).ToHashSet(StringComparer.OrdinalIgnoreCase);
        foreach (var t in triggers)
            if (ids.Add(t.Id))
                items.Add(DeviceItem.Peripheral(t.Name, t.Id, t.Kind) with { Connected = false });
    }

    public static DeviceItem? Resolve(IReadOnlyList<DeviceItem> all, string selector)
    {
        if (int.TryParse(selector, out var index) && index >= 0 && index < all.Count) return all[index];
        var exact = all.FirstOrDefault(d => d.Id.Equals(selector, StringComparison.OrdinalIgnoreCase));
        if (exact is not null) return exact;
        var matches = all.Where(d => d.Name.Contains(selector, StringComparison.OrdinalIgnoreCase) ||
                                     d.Id.Contains(selector, StringComparison.OrdinalIgnoreCase)).Take(2).ToList();
        return matches.Count == 1 ? matches[0] : null;
    }
}
