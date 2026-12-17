using Btwu.Core;

namespace Btwu.Agent;

enum UnlockStatus { Ready, Free, Waiting, Paused, Attention }

static class StatusView
{
    public static UnlockStatus Read(AppConfig cfg, bool installed, bool registered, bool credential, bool disabled)
    {
        var now = DateTime.UtcNow;
        if (disabled || PresenceChannel.ReadSuppressUntil() > now.Ticks) return UnlockStatus.Paused;
        if (!installed || !registered || !credential) return UnlockStatus.Attention;
        if (!cfg.AutoUnlock) return UnlockStatus.Paused;
        var free = Paths.OneClick;
        if (!free && cfg.Triggers.Count == 0) return UnlockStatus.Attention;
        if (!PresenceChannel.TryRead(out var snapshot) || snapshot.OneClick != free ||
            (snapshot.Available && now.Ticks - snapshot.HeartbeatTicks > PresenceChannel.MaxAge.Ticks))
            return UnlockStatus.Attention;
        if (!PresenceChannel.Evaluate(snapshot, now).unlock) return UnlockStatus.Waiting;
        return free ? UnlockStatus.Free : UnlockStatus.Ready;
    }

    public static string Header(this UnlockStatus status) => status switch
    {
        UnlockStatus.Ready or UnlockStatus.Free => "已开启 · 已解锁",
        UnlockStatus.Waiting => "已开启 · 未解锁",
        _ => "未开启 · 未解锁",
    };

    public static Color Background(this UnlockStatus status) => status switch
    {
        UnlockStatus.Ready => Color.FromArgb(211, 244, 233),
        UnlockStatus.Free => Color.FromArgb(235, 225, 251),
        UnlockStatus.Waiting => Color.FromArgb(220, 235, 255),
        UnlockStatus.Paused => Color.FromArgb(226, 231, 238),
        _ => Color.FromArgb(255, 234, 211),
    };

    public static Icon AppIcon { get; } = LoadIcon("KineWinUnlock", 32);
    public static Icon TrayIcon(UnlockStatus status) => LoadIcon(status.ToString(), SystemInformation.SmallIconSize.Width);

    static Icon LoadIcon(string name, int size)
    {
        using var stream = typeof(StatusView).Assembly.GetManifestResourceStream($"StatusIcons.{name}.ico")
            ?? throw new InvalidOperationException($"Missing icon {name}");
        return new Icon(stream, size, size);
    }
}
