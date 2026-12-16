using System.Text.Json;
using System.Text.Json.Nodes;
using Microsoft.UI.Xaml.Controls;

namespace Atrium.Settings;

public sealed partial class MainWindow
{
    // Sync Atrium's Start menu arrangement to the Windows 11 Start menu.
    // One press appends its folders, apps and resource folders after the
    // Windows Start menu's pins; a later press reconciles that trailing part.
    // When the end is not an earlier Atrium part the user chooses to overwrite
    // (backed up first, rolled back in one click below) or append after it.
    private bool _syncingStart;
    private static string WindowsStartBackupInfoPath => Path.Combine(CoreClient.DataDirectory, "windows-start-backup.json");
    private static string WindowsStartBackupPath => Path.Combine(CoreClient.DataDirectory, "windows-start-backup.bin");

    private static int SyncReplyNumber(JsonObject reply, string key) =>
        reply[key] is JsonValue v && v.TryGetValue(out double x) ? (int)x : 0;

    private static bool StartSyncOk(JsonObject reply) =>
        reply["op"] is JsonValue ov && ov.TryGetValue(out string? op) && op == "ok";

    private void RefreshStartSyncBackup()
    {
        bool has = false;
        string text = "";
        try
        {
            if (File.Exists(WindowsStartBackupInfoPath) && File.Exists(WindowsStartBackupPath) &&
                JsonNode.Parse(File.ReadAllText(WindowsStartBackupInfoPath)) is JsonObject o)
            {
                int pins = o["pins"] is JsonValue pv && pv.TryGetValue(out double p) ? (int)p : 0;
                long at = o["createdAt"] is JsonValue av && av.TryGetValue(out double a) ? (long)a : 0;
                string when = at > 0 ? DateTimeOffset.FromUnixTimeMilliseconds(at).ToLocalTime().ToString("yyyy-MM-dd HH:mm") : "";
                text = Loc.F("Backup before overwrite: {0} ({1} pinned items). One-click rollback is available.", when, pins);
                has = true;
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            has = false; // unreadable backup metadata: the rollback button stays hidden
        }
        SideStart.SetSyncBackup(has, text);
    }

    private void SetSyncToWindowsBusy(bool busy, string? status) => SideStart.SetSyncBusy(busy, status);

    private async Task<bool> EnsureCoreForStartSyncAsync()
    {
        if (!_client.Connected)
        {
            await _client.ConnectAsync(800);
            WatchCore();
            ShowStatus(_client.Connected);
        }
        if (_client.Connected) return true;
        SideStart.SetSyncStatus(_client.ConnectionError ?? Loc.T("Atrium is not running"));
        return false;
    }

    private async void OnSyncToWindows()
    {
        if (_syncingStart) return;
        _syncingStart = true;
        SetSyncToWindowsBusy(true, Loc.T("Syncing to the Windows Start menu…"));
        try
        {
            if (!await EnsureCoreForStartSyncAsync()) return;
            var reply = await _client.SyncWindowsStartAsync(null, TimeSpan.FromSeconds(60));
            if (reply == null)
            {
                SideStart.SetSyncStatus(_client.ConnectionError ??
                    Loc.T("Atrium did not respond; the result is not confirmed. Try again later."));
                return;
            }
            if (!StartSyncOk(reply))
            {
                ShowStartSyncError(reply, rollback: false);
                return;
            }
            string result = reply["result"] is JsonValue rv && rv.TryGetValue(out string? r) ? r ?? "" : "";
            if (result == "needs-choice")
            {
                await ChooseStartSyncModeAsync(reply);
                return;
            }
            ShowStartSyncResult(reply);
        }
        finally
        {
            _syncingStart = false;
            SetSyncToWindowsBusy(false, null);
            RefreshStartSyncBackup();
        }
    }

    private async Task ChooseStartSyncModeAsync(JsonObject reply)
    {
        int pins = SyncReplyNumber(reply, "systemPins");
        var dialog = new ContentDialog
        {
            Title = Loc.T("The end of the Windows Start menu is not from an earlier Atrium sync"),
            Content = Loc.F(
                "The Windows Start menu has {0} pinned items and does not end with an earlier Atrium sync. Overwrite the whole Windows Start menu with Atrium's Start menu, or append Atrium's folders and apps after the existing Start menu? Overwriting backs up the original Start menu first so it can be rolled back in one click.",
                pins),
            PrimaryButtonText = Loc.T("Overwrite the Windows Start menu"),
            SecondaryButtonText = Loc.T("Append after the Windows Start menu"),
            CloseButtonText = Loc.T("Cancel"),
            DefaultButton = ContentDialogButton.Secondary,
        };
        var choice = await AskAsync(dialog);
        if (choice is not (ContentDialogResult.Primary or ContentDialogResult.Secondary))
        {
            SideStart.SetSyncStatus(Loc.T("Sync cancelled; the Windows Start menu was not changed."));
            return;
        }
        string mode = choice == ContentDialogResult.Primary ? "overwrite" : "append";
        SideStart.SetSyncStatus(mode == "overwrite"
            ? Loc.T("Overwriting the Windows Start menu…")
            : Loc.T("Appending after the Windows Start menu…"));
        var applied = await _client.SyncWindowsStartAsync(mode, TimeSpan.FromSeconds(60));
        if (applied == null)
        {
            SideStart.SetSyncStatus(_client.ConnectionError ??
                Loc.T("Atrium did not respond; the result is not confirmed. Try again later."));
            return;
        }
        if (!StartSyncOk(applied))
        {
            ShowStartSyncError(applied, rollback: false);
            return;
        }
        ShowStartSyncResult(applied);
    }

    private void ShowStartSyncResult(JsonObject reply)
    {
        string result = reply["result"] is JsonValue rv && rv.TryGetValue(out string? r) ? r ?? "" : "";
        int folders = SyncReplyNumber(reply, "folders"), apps = SyncReplyNumber(reply, "apps"), dirs = SyncReplyNumber(reply, "dirs");
        int added = SyncReplyNumber(reply, "added"), removed = SyncReplyNumber(reply, "removed"), updated = SyncReplyNumber(reply, "updated");
        SideStart.SetSyncStatus(result switch
        {
            "current" => Loc.T("The Windows Start menu already matches Atrium; nothing to change."),
            "appended" => Loc.F(
                "Appended Atrium's Start menu after the Windows Start menu: {0} app folders, {1} apps and {2} resource folders.",
                folders, apps, dirs),
            "overwritten" => Loc.F(
                "Overwrote the Windows Start menu with Atrium's Start menu: {0} app folders, {1} apps and {2} resource folders. The original Start menu was backed up and can be rolled back below.",
                folders, apps, dirs),
            _ => Loc.F(
                "Updated the Atrium part at the end of the Windows Start menu: {0} app folders, {1} apps and {2} resource folders; {3} added, {4} removed, {5} updated.",
                folders, apps, dirs, added, removed, updated),
        });
    }

    private void ShowStartSyncError(JsonObject reply, bool rollback)
    {
        string message = reply["message"] is JsonValue m && m.TryGetValue(out string? text) ? text ?? "" : "";
        SideStart.SetSyncStatus(StartSyncError(message, rollback));
    }

    private async void OnRollbackStart()
    {
        if (_syncingStart) return;
        _syncingStart = true;
        SetSyncToWindowsBusy(true, Loc.T("Rolling back the Windows Start menu…"));
        try
        {
            if (!await EnsureCoreForStartSyncAsync()) return;
            var reply = await _client.RollbackWindowsStartAsync(TimeSpan.FromSeconds(60));
            if (reply == null)
            {
                SideStart.SetSyncStatus(_client.ConnectionError ??
                    Loc.T("Atrium did not respond; the result is not confirmed. Try again later."));
                return;
            }
            if (!StartSyncOk(reply))
            {
                ShowStartSyncError(reply, rollback: true);
                return;
            }
            int restored = SyncReplyNumber(reply, "restored");
            SideStart.SetSyncStatus(Loc.F("{0} pinned items restored from the backup made before the overwrite.", restored));
        }
        finally
        {
            _syncingStart = false;
            SetSyncToWindowsBusy(false, null);
            RefreshStartSyncBackup();
        }
    }

    // The core's sync / rollback error codes, in the page's language.
    private static string StartSyncError(string message, bool rollback) => message switch
    {
        "the core did not answer" => Loc.T("Atrium did not respond; the result is not confirmed. Try again later."),
        "the app list is still being read; try again in a moment" => Loc.T("Atrium is still reading the app list; try again in a moment."),
        "the Atrium start menu has not been customized yet" => Loc.T("The Atrium Start menu has not been customized yet, so there is nothing to sync."),
        "the Atrium start menu is empty" => Loc.T("The Atrium Start menu is empty; there is nothing to sync."),
        "windows 11 is required" => Loc.T("This feature needs the Windows 11 Start menu."),
        "the Windows start menu layout file was not found" => Loc.T("The Windows Start menu layout file (start2.bin) was not found."),
        "the Windows start menu layout could not be read" => Loc.T("The Windows Start menu layout could not be read."),
        "the Windows start menu layout could not be decoded" => Loc.T("The Windows Start menu layout could not be decoded."),
        "the Windows start menu layout could not be saved" => Loc.T("The Windows Start menu layout could not be saved."),
        "the Windows start menu is busy; try again" => Loc.T("The Windows Start menu is busy; close it and try again."),
        "no rollback backup" => Loc.T("There is no overwrite backup to roll back."),
        "the backup could not be restored" => Loc.T("The backed-up Windows Start menu could not be restored."),
        "no host window" => Loc.T("The Atrium core is not ready; try again in a moment."),
        _ when rollback => message.Length > 0 ? Loc.F("Rollback failed: {0}", message) : Loc.T("Rollback failed."),
        _ => message.Length > 0 ? Loc.F("Sync failed: {0}", message) : Loc.T("Sync failed."),
    };
}
