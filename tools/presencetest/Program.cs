using System.Diagnostics;
using Btwu.Agent;
using Btwu.Core;
using Windows.Devices.Bluetooth;

var scratch = Directory.CreateTempSubdirectory("btwu-radio-");
Environment.SetEnvironmentVariable("BTWU_DATA_DIR", scratch.FullName);
Log.Echo = false;
var changes = new TaskCompletionSource<PresenceSnapshot>(TaskCreationOptions.RunContinuationsAsynchronously);
var cfg = new AppConfig
{
    RequiredHidKind = "Any", PollSeconds = 60, GraceSeconds = 45,
    Triggers = [new() { Id = "slow", Kind = "Classic" }, new() { Id = "key", Kind = "BLE" }]
};

try
{
    await VerifyBluetooth();
    await VerifyManual();
    await VerifyPeripherals();
}
finally
{
    foreach (var file in scratch.GetFiles()) file.Delete();
    scratch.Delete();
}

async Task VerifyBluetooth()
{
    await using var agent = new PresenceAgent(cfg);
    agent.Changed += () =>
    {
        if (PresenceChannel.TryRead(out var state)) changes.TrySetResult(state);
    };
    await agent.StartAsync();
    if ((await changes.Task.WaitAsync(TimeSpan.FromSeconds(2))).Present) throw new Exception("initial state");

    var timings = new List<double>();
    long since = 0;
    for (int i = 0; i < 40; i++)
    {
        bool connected = i % 2 == 0;
        changes = new(TaskCreationOptions.RunContinuationsAsynchronously);
        var start = Stopwatch.GetTimestamp();
        BluetoothLEDevice.Key.Set(connected);
        var state = await changes.Task.WaitAsync(TimeSpan.FromSeconds(2));
        timings.Add(Stopwatch.GetElapsedTime(start).TotalMilliseconds);
        if (state.Present != connected || agent.Present != connected || !agent.Monitor.Present)
            throw new Exception("raw state must change immediately, lock grace must survive");
        if (connected && (state.SinceTicks <= since || !PresenceChannel.Evaluate(state, DateTime.UtcNow).unlock))
            throw new Exception("reconnect did not renew the window");
        since = state.SinceTicks;
        await Task.Delay(20);
    }
    timings.Sort();
    Console.WriteLine($"40 simulated edges, event to disk + readback: median {timings[20]:F2} ms, max {timings[^1]:F2} ms");

    // Redundant events do not refresh the timestamp or publish during absence.
    PresenceChannel.TryRead(out var before);
    Parallel.For(0, 100, _ => BluetoothLEDevice.Key.Set(false));
    await Task.Delay(200);
    if (!PresenceChannel.TryRead(out var after) || after.HeartbeatTicks != before.HeartbeatTicks)
        throw new Exception("duplicate publication");
    Console.WriteLine("Idle writes suppressed, grace isolated, slow device did not block");

    changes = new(TaskCreationOptions.RunContinuationsAsynchronously);
    BluetoothLEDevice.Key.Set(true);
    var first = await changes.Task.WaitAsync(TimeSpan.FromSeconds(2));
    await Task.Delay(cfg.HeartbeatMilliseconds + 500);
    if (!PresenceChannel.TryRead(out var renewed) || renewed.HeartbeatTicks <= first.HeartbeatTicks ||
        renewed.SinceTicks != first.SinceTicks || !PresenceChannel.Evaluate(renewed, DateTime.UtcNow).unlock)
        throw new Exception("heartbeat renewal");
    Console.WriteLine("Heartbeat renewed without resetting the connection window");
}

async Task VerifyManual()
{
    if (Paths.OneClick) throw new Exception("manual opt-in must default off");
    File.WriteAllText(Paths.AutoSubmitFile, "");
    Paths.SetOneClick(true, "S-1-5-21-1234");
    if (File.Exists(Paths.AutoSubmitFile)) throw new Exception("legacy auto-submit is still enabled");
    await using var agent = new PresenceAgent(new AppConfig { UnlockWindowSeconds = 20 });
    changes = new(TaskCreationOptions.RunContinuationsAsynchronously);
    agent.Changed += () =>
    {
        if (PresenceChannel.TryRead(out var state)) changes.TrySetResult(state);
    };
    await agent.StartAsync();
    var snapshot = await changes.Task.WaitAsync(TimeSpan.FromSeconds(2));
    bool Eligible(int seconds = 0) => PresenceChannel.Evaluate(snapshot, DateTime.UtcNow.AddSeconds(seconds)).unlock;
    if (!snapshot.OneClick || snapshot.Present || snapshot.UnlockWindowSeconds != 0 || !Eligible() || Eligible(16))
        throw new Exception("invalid manual heartbeat or expiry");
    File.WriteAllText(Paths.PauseFile, DateTime.UtcNow.AddMinutes(1).Ticks.ToString());
    if (Eligible()) throw new Exception("pause");
    File.Delete(Paths.PauseFile);
    File.WriteAllText(Paths.DisableCpFile, "");
    if (Eligible()) throw new Exception("disabled");
    File.Delete(Paths.DisableCpFile);
    if (!Eligible()) throw new Exception("resume");
    Paths.SetOneClick(false, "");
    if (Eligible()) throw new Exception("revocation");
    Console.WriteLine("Manual opt-in, expiry, pause, disable, resume and revocation passed");
}

static async Task VerifyPeripherals()
{
    if (DeviceNodes.ClassifyUsb("USB Receiver", "") != "Receiver" ||
        DeviceNodes.ClassifyUsb("Wireless 2.4GHz", "") != "Receiver" ||
        DeviceNodes.ClassifyUsb("Generic hub", "USBHUB3") != "Dock" ||
        DeviceNodes.ClassifyUsb("Unknown", "") != "USB" ||
        DeviceNodes.Matches("USB", @"USB\VID_1000&PID_1234&MI_00\1") ||
        DeviceNodes.Matches("Display", @"USB\VID_1000&PID_1234\2") ||
        !DeviceNodes.Matches("Display", @"DISPLAY\TEST\3"))
        throw new Exception("unexpected peripheral classification");
    int count = 0;
    foreach (var usb in DeviceNodes.UsbDevices())
    {
        using var watch = DeviceNodes.Watch(usb.Kind, usb.Id, () => { });
        if (watch == null || !DeviceNodes.Connected(usb.Kind, usb.Id))
            throw new Exception("USB subscription or connectivity");
        var cfg = new AppConfig
        {
            RequiredHidKind = "Any",
            Triggers = [new() { Id = usb.Id, Kind = usb.Kind, Name = usb.Name }]
        };
        await using var agent = new PresenceAgent(cfg);
        await agent.StartAsync();
        if (!agent.Present || !PresenceChannel.TryRead(out var state) || !state.Present || state.OneClick)
            throw new Exception("USB agent must publish device heartbeat");
        cfg.RequiredHidKind = "Keyboard";
        await using var restricted = new PresenceMonitor(cfg);
        await restricted.StartAsync();
        if (restricted.RawConnected) throw new Exception("USB accepted despite Bluetooth keyboard filter");
        count++;
    }
    Console.WriteLine($"Peripheral classification passed, {count} local USB nodes checked");
}

namespace Btwu.Core
{
    public record DeviceItem(string Id, string Name, string Kind, DeviceIdentity Identity);
}

namespace Windows.Devices.Bluetooth
{
    public enum BluetoothConnectionStatus { Disconnected, Connected }
    public class Radio<T> : IDisposable where T : Radio<T>
    {
        public event Action<T, object>? ConnectionStatusChanged;
        public BluetoothConnectionStatus ConnectionStatus { get; private set; }
        public void Set(bool connected)
        {
            ConnectionStatus = connected ? BluetoothConnectionStatus.Connected : BluetoothConnectionStatus.Disconnected;
            ConnectionStatusChanged?.Invoke((T)this, EventArgs.Empty);
        }
        public void Dispose() { }
    }
    public sealed class BluetoothLEDevice : Radio<BluetoothLEDevice>
    {
        public static readonly BluetoothLEDevice Key = new();
        public static ValueTask<BluetoothLEDevice> FromIdAsync(string id) => new(Key);
    }
    public sealed class BluetoothDevice : Radio<BluetoothDevice>
    {
        public static ValueTask<BluetoothDevice> FromIdAsync(string id) => new(new TaskCompletionSource<BluetoothDevice>().Task);
    }
    public static class AsyncExtensions
    {
        public static Task<T> AsTask<T>(this ValueTask<T> task, CancellationToken token) => task.AsTask().WaitAsync(token);
    }
}
