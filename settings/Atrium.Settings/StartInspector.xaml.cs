using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;

namespace Atrium.Settings;

/// <summary>Start menu inspector options.</summary>
public sealed partial class StartInspector : UserControl
{
    private Func<BarSettings>? _settings;
    private Func<bool>? _isLoading;
    private Action? _onChanged;
    private Action? _onSyncWindows;
    private Action? _onRollbackWindows;

    public StartInspector()
    {
        InitializeComponent();
    }

    internal void BindStartSync(Action onSyncWindows, Action onRollbackWindows)
    {
        _onSyncWindows = onSyncWindows;
        _onRollbackWindows = onRollbackWindows;
    }

    private void OnSyncToWindows(object sender, RoutedEventArgs e) => _onSyncWindows?.Invoke();

    private void OnRollbackStart(object sender, RoutedEventArgs e) => _onRollbackWindows?.Invoke();

    internal void SetSyncBusy(bool busy, string? status)
    {
        SyncToWindowsButton.IsEnabled = !busy;
        RollbackStartButton.IsEnabled = !busy;
        SyncToWindowsProgress.IsActive = busy;
        SyncToWindowsProgress.Visibility = busy ? Visibility.Visible : Visibility.Collapsed;
        if (status != null) SyncToWindowsStatus.Text = status;
    }

    internal void SetSyncStatus(string text) => SyncToWindowsStatus.Text = text;

    internal void SetSyncBackup(bool has, string text)
    {
        RollbackStartButton.Visibility = has ? Visibility.Visible : Visibility.Collapsed;
        SyncToWindowsBackupText.Text = text;
        SyncToWindowsBackupText.Visibility = has ? Visibility.Visible : Visibility.Collapsed;
    }

    internal void Bind(Func<BarSettings> settings, Func<bool> isLoading, Action onChanged)
    {
        _settings = settings;
        _isLoading = isLoading;
        _onChanged = onChanged;
    }

    internal void Load(BarSettings s)
    {
        ShowStartSwitch.IsOn = s.ShowStart;
        StartHideLabelsSwitch.IsOn = s.StartHideLabels;
        StartTraySwitch.IsOn = s.StartTray;
        StartStatusSwitch.IsOn = s.StartStatus;
        StartCenteredSwitch.IsOn = s.StartCentered;
        StartWithBarSwitch.IsOn = s.StartWithBar;
        (s.StartSize switch { "small" => StartSmall, "large" => StartLarge, "xlarge" => StartXLarge, _ => StartMedium }).IsChecked = true;
        (s.StartIcon switch { "small" => StartIconSmall, "large" => StartIconLarge, "xlarge" => StartIconXLarge, _ => StartIconMedium }).IsChecked = true;
    }

    private void Apply(Action<BarSettings> update)
    {
        if (_isLoading?.Invoke() != false || _settings == null) return;
        update(_settings());
        _onChanged?.Invoke();
    }

    private void OnStartToggled(object sender, RoutedEventArgs e) => Apply(s =>
    {
        s.ShowStart = ShowStartSwitch.IsOn;
        s.StartHideLabels = StartHideLabelsSwitch.IsOn;
        s.StartTray = StartTraySwitch.IsOn;
        s.StartStatus = StartStatusSwitch.IsOn;
        s.StartCentered = StartCenteredSwitch.IsOn;
        s.StartWithBar = StartWithBarSwitch.IsOn;
    });

    private void OnStartSizeChecked(object sender, RoutedEventArgs e)
    {
        if (sender is RadioButton { Tag: string tag }) Apply(s => s.StartSize = tag);
    }

    private void OnStartIconSizeChecked(object sender, RoutedEventArgs e)
    {
        if (sender is RadioButton { Tag: string tag }) Apply(s => s.StartIcon = tag);
    }
}
