/*
This file is part of BearGram, a personal build of Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

class History;
class HistoryItem;
class PeerData;

namespace Main {
class Session;
} // namespace Main

namespace Ui {
class PopupMenu;
class Show;
} // namespace Ui

namespace BearGram {

// Logger of deleted and edited messages.
//
// Deleted: when the server deletes messages in a tracked chat, the items are
// not destroyed but kept with a "удалено" mark. Telegram Desktop does not
// store message history on disk and loads it from the server again after a
// restart, so a full copy of each kept message (the serialized MTPMessage)
// is saved in tdata/beargram_deleted.json and put back into the history
// slices received from the server (see InjectDeleted).
// Edited: the previous text is saved in tdata/beargram_log.json and shown by
// "История правок" in the message menu.
//
// Which chats are tracked: a mode for private chats and one for groups and
// channels (Settings::logPrivateMode / logGroupsMode), plus per-chat lists.

enum class LogMode {
	Off = 0,
	Selected = 1,
	AllExcept = 2,
};

[[nodiscard]] bool IsTracked(not_null<PeerData*> peer);
[[nodiscard]] LogMode ModeFor(not_null<PeerData*> peer);
// Turns logging for the chat on or off (per-chat switch). Also removes the
// wipe mark of ClearPeer / ClearAll for this chat, so new deletions can be
// saved again after a cleanup.
bool ToggleTracked(not_null<PeerData*> peer);

// Returns true if the item is kept (then it must not be destroyed).
bool KeepDeleted(not_null<HistoryItem*> item);
[[nodiscard]] bool IsKeptDeleted(not_null<const HistoryItem*> item);

// A deleted message that is not loaded (the history was unloaded or the
// chat is closed): its copy from the raw cache of this session is saved.
// peerId is empty for users and basic groups, their ids are common.
void KeepDeletedById(
	not_null<Main::Session*> session,
	PeerId peerId,
	MsgId id);

// The chat is deleted or cleared (by the user here): every message of it
// that is loaded or was received in this session is saved as deleted, so
// it stays in the chat with the "удалено" mark. Removed only by hand, in
// the BearGram settings.
void KeepHistory(not_null<History*> history);

// Right after the chat was cleared here: the kept messages are shown again.
// Without it the cleared chat is marked as fully loaded and empty, so it
// would not ask for messages (and get the kept ones) until a restart.
void RestoreKept(not_null<History*> history);

// Call before an edit from the server is applied.
void RecordEdit(not_null<HistoryItem*> item, const QString &newText);

// Remembers the raw message as it came from the server, so that a full copy
// can be saved if the message gets deleted. Mirrored to
// tdata/beargram_raw.json, so restarts keep it.
void RememberRaw(not_null<PeerData*> peer, const MTPMessage &message);

// Adds the saved deleted messages that belong to the range of this slice.
// older == true for History::addOlderSlice, false for addNewerSlice.
// Must be called before the slice is added to the history.
// Never restores copies of chats that are not tracked right now or whose
// copies were saved before ClearPeer / ClearAll wiped them, so cleanup
// survives restarts and the per-chat switch stops restoring.
void InjectDeleted(
	not_null<History*> history,
	QVector<MTPMessage> &slice,
	bool older);

void AddEditHistoryAction(
	not_null<Ui::PopupMenu*> menu,
	not_null<HistoryItem*> item,
	std::shared_ptr<Ui::Show> show);

// The user cleared the history or deleted the chat.
void ForgetPeer(not_null<PeerData*> peer);

// What is saved for the chat: deleted copies and edit history, in bytes.
[[nodiscard]] int64 SavedSize(not_null<PeerData*> peer);

// Whether an export would contain anything: deleted copies, edit history
// or raw copies of the messages of this session.
[[nodiscard]] bool HasExportData(not_null<PeerData*> peer);

// "Очистить сохранённое" in the chat menu: everything saved for this chat
// is erased, its kept deleted messages disappear from it and a persisted
// wipe mark (the time of the cleanup) blocks every saved copy made before
// it from coming back after a restart, so cleanup survives even a lost
// background write. Logging can be turned on again with ToggleTracked.
// The files are flushed to disk synchronously, so cleanup cannot be lost
// to a pending background write.
void ClearPeer(not_null<PeerData*> peer);

// Destroys all kept deleted messages and erases the edit history. Like
// ClearPeer, but the wipe mark covers every chat of every account (stored
// as bare "<self>:" keys) and every raw copy is dropped too.
void ClearAll();

// Serializes everything saved for one chat (deleted copies and edit
// history) into a JSON document, so a chat can be moved or backed up.
[[nodiscard]] QByteArray ExportPeer(not_null<PeerData*> peer);
// The file for FileDialog::GetWritePath, with a readable name.
[[nodiscard]] QString ExportSuggestedName(not_null<PeerData*> peer);
// Reads a document made by ExportPeer. Returns false if it is not one.
bool ImportPeer(
	not_null<Main::Session*> session,
	const QByteArray &content);

} // namespace BearGram
