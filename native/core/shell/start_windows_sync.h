// Atrium's Start menu arrangement -> the Windows 11 Start menu (start2.bin).
// One press appends the arrangement (its app folders, standalone apps and
// resource folders) after the Windows Start menu's pins. Later presses only
// bring that trailing Atrium part up to date; when the pins do not end in an
// earlier Atrium part, the caller chooses between overwriting the Windows
// Start menu (with an automatic backup for a one-click rollback) and appending
// after it.
#pragma once

#include "shell/app_catalog.h"
#include "shell/start_layout.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace atrium {

// An entry of the block written at the end of the Windows start menu's
// pinnedList: an app, a folder of apps, or a resource folder (a directory tile).
struct WindowsStartBlockEntry {
    enum class Kind { App, Folder, Directory } kind = Kind::App;
    std::wstring id;                  // Windows pin id; for a folder its "{GUID}"
    std::wstring name;                // a folder's name
    std::vector<std::wstring> items;  // a folder's pin ids, in order

    bool Folder() const { return kind == Kind::Folder; }
};

// Filled on the UI thread (WM_ATRIUM_START_SYNC).
struct StartSyncRequest {
    std::wstring mode;      // "" = scan/reconcile; "overwrite"; "append"
    std::wstring result;    // current | synced | appended | overwritten | needs-choice
    int added = 0, removed = 0, updated = 0;
    int folders = 0, apps = 0, dirs = 0, total = 0;
    int systemPins = 0;     // pinnedList entries before this operation
    bool backup = false;    // a rollback backup exists afterwards
    int backupPins = 0;     // pins in that backup
    std::int64_t backupAt = 0; // unix ms of that backup (0 unknown)
    std::wstring error;     // error code; empty on success
};

// Filled on the UI thread (WM_ATRIUM_START_SYNC_ROLLBACK).
struct StartRollbackRequest {
    int restored = 0;       // pinnedList entries of the restored start menu
    std::wstring error;
};

// The Windows 11 Start menu layout file and the Atrium-side state.
std::wstring WindowsStart2BinPath();
std::wstring WindowsStartBackupPath();     // start2.bin bytes before an overwrite
std::wstring WindowsStartBackupInfoPath(); // backup metadata (createdAt, pins)
std::wstring WindowsStartBackupStatePath(); // sync state before that overwrite
std::wstring WindowsStartSyncStatePath();  // the last Atrium block written

// start2.bin encryption (MT19937 key schedule + AES-256-CBC, PKCS#7).
bool DecodeStart2Bin(const std::vector<unsigned char>& data, std::string& jsonUtf8);
bool EncodeStart2Bin(const std::string& jsonUtf8, std::vector<unsigned char>& data);

// Atrium's layout -> the Windows start menu block. Folder GUIDs are reused
// through `folderGuids` (keyed by the tile's "folder:<n>" id), so a folder
// keeps its place and only its name / apps change when the user edits it.
std::vector<WindowsStartBlockEntry> BuildWindowsStartBlock(const StartLayout& layout, const std::vector<CatalogApp>& apps,
                                                           std::map<std::wstring, std::wstring>& folderGuids, bool& empty);

// Scan (mode empty), overwrite or append; fills `request`.
void SyncWindowsStartFromAtrium(const StartLayout& layout, const std::vector<CatalogApp>& apps, StartSyncRequest& request);
void RollbackWindowsStart(StartRollbackRequest& request);

} // namespace atrium
