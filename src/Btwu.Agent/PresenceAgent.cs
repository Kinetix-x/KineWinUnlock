using System.Globalization;
using System.Runtime.InteropServices;
using Btwu.Core;
using Microsoft.Win32;

namespace Btwu.Agent;

/// <summary>
/// The resident half of the product: watches the trigger devices, publishes presence.dat for the
/// credential provider, and locks the workstation when the device walks away.
///
/// Shared by <c>btwu run</c> (headless, what the scheduled task normally starts) and <c>btwu tray</c>
/// (same engine with a notification-area UI) so both modes behave identically.
/// </summary>
sealed class PresenceAgent : IAsyncDisposable
{
    [DllImport("user32.dll", SetLastError = true)]
    static extern bool LockWorkStation();

    readonly AppConfig _cfg;
    readonly bool _oneClick = Paths.OneClick;
    readonly long _epoch = DateTime.UtcNow.Ticks;
    long _startedTick;
    bool _lockArmed;
    long _nextWrite;
    int _failures;
    (bool Present, long Since)? _published;

    public PresenceAgent(AppConfig cfg)
    {
        _cfg = cfg;
        Monitor = new PresenceMonitor(_oneClick ? new AppConfig() : cfg);
        _lockArmed = !cfg.RequireSeenPresentBeforeLocking;
        if (!_oneClick && cfg.LockOnAbsence) Monitor.PresenceChanged += OnPresenceChanged;
    }

    public PresenceMonitor Monitor { get; }

    /// <summary>Raised whenever presence or the published state changes; used by the tray to repaint.</summary>
    public event Action? Changed;

    public bool Present => _oneClick || Monitor.RawConnected;

    public async Task StartAsync()
    {
        _startedTick = Environment.TickCount64;

        // Sweep temp files a previous, hard-killed process left behind. Config-time only: the publish
        // path is not the place to spend IO on housekeeping.
        PresenceChannel.CleanupStaleTempFiles();

        // Only the optional lock-on-absence policy needs manual-unlock notifications.
        if (!_oneClick && _cfg.LockOnAbsence)
        {
            try { SystemEvents.SessionSwitch += OnSessionSwitch; }
            catch (Exception ex) { Log.Warn($"session events unavailable: {ex.Message}"); }
        }

        await Monitor.StartAsync(Publish);
        Log.Info($"agent running (pid {Environment.ProcessId}), autoUnlock={_cfg.AutoUnlock}, " +
                 $"unlockWindow={_cfg.UnlockWindowSeconds}s");
    }

    void OnPresenceChanged(bool present)
    {
        if (present) _lockArmed = true;

        if (present || !_lockArmed) return;

        var uptime = TimeSpan.FromMilliseconds(Environment.TickCount64 - _startedTick);
        if (uptime < TimeSpan.FromSeconds(_cfg.StartupGraceSeconds))
        {
            Log.Info($"absence ignored - still inside startup grace ({uptime.TotalSeconds:F0}s)");
            return;
        }

        // An unlock happened moments ago, which means the keyboard was right here. A BLE keyboard that
        // just went quiet is asleep, not gone - and locking now would lock the screen the user was just
        // let into. Both sources of "an unlock just happened" land in the same file: the provider writes
        // it when it completes an unlock itself, and this agent writes it when Windows reports one that
        // went through a built-in provider (PIN, Windows Hello).
        var remaining = PresenceChannel.ReadUnlockCooldownUntil() - DateTime.UtcNow.Ticks;
        if (remaining > 0)
        {
            Log.Info($"absence ignored - inside the post-unlock dwell " +
                     $"({remaining / TimeSpan.TicksPerSecond}s left)");
            return;
        }

        Log.Info("trigger device gone -> locking workstation");
        if (!LockWorkStation()) Log.Warn($"LockWorkStation failed: {Marshal.GetLastWin32Error()}");
    }

    void OnSessionSwitch(object? sender, SessionSwitchEventArgs e)
    {
        if (e.Reason != SessionSwitchReason.SessionUnlock) return;

        // A manual unlock leaves nothing behind in the data directory, so record the dwell here too,
        // with the same meaning and the same file the provider uses.
        try
        {
            Directory.CreateDirectory(Paths.DataDir);
            File.WriteAllText(Paths.UnlockCooldownFile,
                (DateTime.UtcNow.Ticks + PresenceChannel.PostUnlockDwell.Ticks)
                    .ToString(CultureInfo.InvariantCulture));
            Log.Info($"session unlocked -> post-unlock dwell " +
                     $"({PresenceChannel.PostUnlockDwell.TotalSeconds:F0}s)");
        }
        catch (Exception ex)
        {
            Log.Warn($"cannot publish the post-unlock dwell: {ex.Message}");
        }
    }

    // Runs on the monitor's single reader. Never renew a heartbeat from a cached
    // answer while Bluetooth is stalled. Return the next publication deadline in ms.
    int Publish(bool present, long since)
    {
        var active = present || _oneClick;
        if (_oneClick) since = _epoch;
        var changed = _published != (present, since);
        var remaining = _nextWrite - Environment.TickCount64;
        if (!changed && _failures == 0)
        {
            if (!active) return int.MaxValue;
            if (remaining > 0) return (int)remaining;
        }

        var snapshot = new PresenceSnapshot
        {
            Present = present,
            OneClick = _oneClick,
            SinceTicks = since,
            HeartbeatTicks = DateTime.UtcNow.Ticks,
            SuppressUntilTicks = active ? PresenceChannel.ReadSuppressUntil() : 0,
            AutoUnlock = _cfg.AutoUnlock,
            UnlockWindowSeconds = _oneClick ? 0 : _cfg.UnlockWindowSeconds,
        };

        if (!PresenceChannel.Write(snapshot))
        {
            if (++_failures == 1 || _failures % 20 == 0)
                Log.Error($"cannot publish presence ({_failures} attempts), retrying");
            return Math.Min(5000, _failures * 500);
        }

        _published = (present, since);
        _failures = 0;
        var interval = Math.Clamp(_cfg.HeartbeatMilliseconds, 1000, 7000);
        _nextWrite = Environment.TickCount64 + interval;
        if (changed)
        {
            Changed?.Invoke();
            Log.Info(_oneClick ? "manual unlock ready" : $"published presence -> {(present ? "CONNECTED" : "DISCONNECTED")}");
        }
        return active ? interval : int.MaxValue;
    }

    public async ValueTask DisposeAsync()
    {
        await Monitor.DisposeAsync();
        if (!_oneClick && _cfg.LockOnAbsence)
        {
            try { SystemEvents.SessionSwitch -= OnSessionSwitch; } catch { }
        }
        PresenceChannel.Write(PresenceSnapshot.Absent(DateTime.UtcNow.Ticks));
        Log.Info("agent stopped");
    }
}
