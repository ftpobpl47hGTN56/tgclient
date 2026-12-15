/*
This file is part of BearGram, a personal build of Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "beargram/beargram_deleted_log.h"
#include "api/api_text_entities.h"
#include "apiwrap.h"
#include "base/timer.h"
#include "base/unixtime.h"
#include "beargram/beargram_settings.h"
#include "core/application.h"
#include "data/data_histories.h"
#include "data/data_types.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/view/history_view_element.h"
#include "lang/lang_keys.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "settings.h"
#include "ui/layers/generic_box.h"
#include "ui/layers/show.h"
#include "ui/text/text_utilities.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/popup_menu.h"
#include "ui/vertical_list.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QRegularExpression>
#include <QtCore/QSaveFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>

#include <algorithm>
#include <atomic>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <tuple>

namespace BearGram {
namespace {

// How many raw messages of logged chats are kept, so that a full copy can be
// saved when one of them is deleted. They live in memory and are mirrored to
// tdata/beargram_raw.json, so a restart does not lose them.
constexpr auto kRawCacheLimit = 40000;
constexpr auto kRawSaveDelay = crl::time(3000);

struct EditVersion {
	TimeId date = 0;
	QString text;
};

struct DeletedEntry {
	TimeId deletedAt = 0;
	int layer = 0;
	QByteArray raw; // Serialized MTPMessage.
};

using RawKey = std::tuple<uint64, uint64, int64>; // self, peer, msg

struct State {
	bool loaded = false;
	base::flat_set<QString> selected;  // "<self>:<peer>"
	base::flat_set<QString> except;    // "<self>:<peer>"
	base::flat_map<QString, std::vector<EditVersion>> edits; // "<self>:<peer>:<msg>"
	base::flat_set<QString> kept;      // "<self>:<peer>:<msg>"

	// "<self>:<peer>" -> msg id -> saved copy. Saved to disk.
	std::map<QString, std::map<int64, DeletedEntry>> deleted;

	// Raw messages of logged chats, memory mirror of tdata/beargram_raw.json.
	std::map<RawKey, QByteArray> raw;
	std::deque<RawKey> rawOrder;
	bool rawDirty = false;

	// (self, msg) -> peer for chats with common message ids (users and
	// basic groups): their deletions come with ids only.
	std::map<std::pair<uint64, int64>, uint64> rawPeers;

	// Chats wiped by ClearPeer / ClearAll ("Очистить сохранённое") with the
	// time of the wipe: copies saved before it must not come back, even if
	// the wipe write itself was lost and a stale file still holds them.
	// Holds "<self>:<peer>" keys and, after ClearAll, bare "<self>:" keys.
	base::flat_map<QString, TimeId> cleared;
};

[[nodiscard]] QString LogPath() {
	return cWorkingDir() + u"tdata/beargram_log.json"_q;
}

// The self part of a PeerKey ("<self>:"), as stored in cleared for the
// chats wiped by ClearAll.
[[nodiscard]] QString SelfClearedKey(uint64 self) {
	return QString::number(self) + ':';
}

// True when the chat was wiped and every saved copy of its messages that
// could come back was saved before the wipe. ClearAll marks "<self>:" for
// every chat of the account at once.
[[nodiscard]] bool IsClearedSince(
		const State &state,
		const QString &peerKey,
		TimeId at) {
	const auto i = state.cleared.find(peerKey);
	if (i != end(state.cleared) && at <= i->second) {
		return true;
	}
	const auto j = state.cleared.find(
		SelfClearedKey(peerKey.section(':', 0, 0).toULongLong()));
	return j != end(state.cleared) && at <= j->second;
}

[[nodiscard]] QString DeletedPath() {
	return cWorkingDir() + u"tdata/beargram_deleted.json"_q;
}

[[nodiscard]] QString RawPath() {
	return cWorkingDir() + u"tdata/beargram_raw.json"_q;
}

[[nodiscard]] QByteArray SerializeMessage(const MTPMessage &message) {
	auto buffer = mtpBuffer();
	message.write(buffer);
	return QByteArray(
		reinterpret_cast<const char*>(buffer.constData()),
		buffer.size() * sizeof(mtpPrime));
}

[[nodiscard]] std::optional<MTPMessage> ParseMessage(
		const QByteArray &bytes) {
	if (bytes.isEmpty() || (bytes.size() % sizeof(mtpPrime))) {
		return std::nullopt;
	}
	auto buffer = mtpBuffer();
	buffer.resize(bytes.size() / sizeof(mtpPrime));
	memcpy(buffer.data(), bytes.constData(), bytes.size());
	const mtpPrime *from = buffer.constData();
	const auto end = from + buffer.size();
	auto result = MTPMessage();
	if (!result.read(from, end) || from != end) {
		return std::nullopt;
	}
	return result;
}

[[nodiscard]] RawKey MakeRawKey(not_null<PeerData*> peer, MsgId id) {
	return {
		uint64(peer->session().userId().bare),
		uint64(peer->id.value),
		int64(id.bare),
	};
}

// A copy for messages that were loaded before logging was turned on for the
// chat: text, sender and date only, media can't be restored from it.
[[nodiscard]] MTPMessage BuildFallbackMessage(
		not_null<HistoryItem*> item) {
	using Flag = MTPDmessage::Flag;
	const auto history = item->history();
	auto text = item->originalText();
	if (item->media()) {
		auto prefix = TextWithEntities{
			u"[вложение не сохранено]"_q,
		};
		if (!text.text.isEmpty()) {
			prefix.append(u"\n"_q);
		}
		text = prefix.append(std::move(text));
	}
	const auto entities = Api::EntitiesToMTP(
		&history->session(),
		text.entities,
		Api::ConvertOption::SkipLocal);
	auto flags = MTPDmessage::Flags(0) | Flag::f_from_id;
	if (item->out()) {
		flags |= Flag::f_out;
	}
	if (item->isPost()) {
		flags |= Flag::f_post;
	}
	if (!entities.v.isEmpty()) {
		flags |= Flag::f_entities;
	}
	return MTP_message(
		MTP_flags(flags),
		MTP_int(int(item->id.bare)),
		peerToMTP(item->from()->id),
		MTPint(), // from_boosts_applied
		MTPstring(), // from_rank
		peerToMTP(history->peer->id),
		MTPPeer(), // saved_peer_id
		MTPMessageFwdHeader(),
		MTPlong(), // via_bot_id
		MTPlong(), // via_business_bot_id
		MTPPeer(), // guestchat_via_from
		MTPMessageReplyHeader(),
		MTP_int(item->date()),
		MTP_string(text.text),
		MTPMessageMedia(),
		MTPReplyMarkup(),
		entities,
		MTPint(), // views
		MTPint(), // forwards
		MTPMessageReplies(),
		MTPint(), // edit_date
		MTPstring(), // post_author
		MTPlong(), // grouped_id
		MTPMessageReactions(),
		MTPVector<MTPRestrictionReason>(),
		MTPint(), // ttl_period
		MTPint(), // quick_reply_shortcut_id
		MTPlong(), // effect
		MTPFactCheck(),
		MTPint(), // report_delivery_until_date
		MTPlong(), // paid_message_stars
		MTPSuggestedPost(),
		MTPint(), // schedule_repeat_period
		MTPstring(), // summary_from_language
		MTPRichMessage());
}

void LoadDeleted(State &state) {
	auto file = QFile(DeletedPath());
	if (!file.open(QIODevice::ReadOnly)) {
		return;
	}
	const auto object = QJsonDocument::fromJson(file.readAll()).object();
	const auto peers = object.value(u"peers"_q).toObject();
	for (auto i = peers.begin(); i != peers.end(); ++i) {
		const auto peerKey = i.key();
		const auto messages = i.value().toObject();
		for (auto j = messages.begin(); j != messages.end(); ++j) {
			const auto entry = j.value().toObject();
			const auto raw = QByteArray::fromBase64(
				entry.value(u"raw"_q).toString().toLatin1());
			if (raw.isEmpty()) {
				continue;
			}
			const auto msgId = j.key().toLongLong();
			const auto deletedAt = TimeId(entry.value(u"at"_q).toInteger());
			if (IsClearedSince(state, peerKey, deletedAt)) {
				continue;
			}
			state.deleted[peerKey][msgId] = DeletedEntry{
				.deletedAt = deletedAt,
				.layer = int(entry.value(u"layer"_q).toInt()),
				.raw = raw,
			};
			state.kept.emplace(peerKey + ':' + QString::number(msgId));
		}
	}
}

void LoadRaw(State &state) {
	auto file = QFile(RawPath());
	if (!file.open(QIODevice::ReadOnly)) {
		return;
	}
	const auto object = QJsonDocument::fromJson(file.readAll()).object();
	const auto selfs = object.value(u"selfs"_q).toObject();
	for (auto i = selfs.begin(); i != selfs.end(); ++i) {
		const auto self = i.key().toULongLong();
		const auto peers = i.value().toObject();
		for (auto j = peers.begin(); j != peers.end(); ++j) {
			const auto peer = j.key().toULongLong();
			const auto messages = j.value().toObject();
			for (auto k = messages.begin(); k != messages.end(); ++k) {
				const auto raw = QByteArray::fromBase64(
					k.value().toString().toLatin1());
				if (raw.isEmpty()) {
					continue;
				}
				const auto msg = k.key().toLongLong();
				const auto key = RawKey{ self, peer, msg };
				if (!state.raw.contains(key)) {
					state.raw.emplace(key, raw);
					state.rawOrder.push_back(key);
				}
				if (!peerIsChannel(PeerId(peer))) {
					state.rawPeers[{ self, msg }] = peer;
				}
			}
		}
	}
}

[[nodiscard]] QString PeerKey(not_null<PeerData*> peer) {
	return QString::number(peer->session().userId().bare)
		+ ':'
		+ QString::number(peer->id.value);
}

[[nodiscard]] QString ItemKey(not_null<const HistoryItem*> item) {
	return PeerKey(item->history()->peer)
		+ ':'
		+ QString::number(item->id.bare);
}

void Load(State &state) {
	state.loaded = true;
	auto file = QFile(LogPath());
	if (file.open(QIODevice::ReadOnly)) {
		const auto object = QJsonDocument::fromJson(file.readAll()).object();
		for (const auto &value : object.value(u"selected"_q).toArray()) {
			state.selected.emplace(value.toString());
		}
		for (const auto &value : object.value(u"except"_q).toArray()) {
			state.except.emplace(value.toString());
		}
		const auto edits = object.value(u"edits"_q).toObject();
		for (auto i = edits.begin(); i != edits.end(); ++i) {
			auto &list = state.edits[i.key()];
			for (const auto &value : i.value().toArray()) {
				const auto entry = value.toObject();
				list.push_back({
					.date = TimeId(entry.value(u"date"_q).toInteger()),
					.text = entry.value(u"text"_q).toString(),
				});
			}
		}
		const auto cleared = object.value(u"cleared"_q).toObject();
		for (auto i = cleared.begin(); i != cleared.end(); ++i) {
			state.cleared[i.key()] = TimeId(i.value().toInteger());
		}
	}
	// Last: the saved copies are filtered by the wipe marks above.
	LoadDeleted(state);
	LoadRaw(state);
}

[[nodiscard]] State &Instance() {
	static auto state = State();
	if (!state.loaded) {
		Load(state);
	}
	return state;
}

// The files are made in the background: with many saved messages the
// JSON and base64 of the whole file took long enough on the main thread to
// freeze the app ("Не отвечает") every time something was saved.
using DeletedMap = std::map<QString, std::map<int64, DeletedEntry>>;
using EditsMap = base::flat_map<QString, std::vector<EditVersion>>;

struct LogSnapshot {
	base::flat_set<QString> selected;
	base::flat_set<QString> except;
	EditsMap edits;
	base::flat_map<QString, TimeId> cleared;
};

[[nodiscard]] QByteArray SerializeLog(const LogSnapshot &state) {
	auto selected = QJsonArray();
	for (const auto &key : state.selected) {
		selected.push_back(key);
	}
	auto except = QJsonArray();
	for (const auto &key : state.except) {
		except.push_back(key);
	}
	auto edits = QJsonObject();
	for (const auto &[key, list] : state.edits) {
		auto array = QJsonArray();
		for (const auto &version : list) {
			auto entry = QJsonObject();
			entry.insert(u"date"_q, qint64(version.date));
			entry.insert(u"text"_q, version.text);
			array.push_back(entry);
		}
		edits.insert(key, array);
	}
	auto cleared = QJsonObject();
	for (const auto &[key, at] : state.cleared) {
		cleared.insert(key, qint64(at));
	}
	auto object = QJsonObject();
	object.insert(u"version"_q, 2);
	object.insert(u"selected"_q, selected);
	object.insert(u"except"_q, except);
	object.insert(u"edits"_q, edits);
	object.insert(u"cleared"_q, cleared);
	return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

[[nodiscard]] QByteArray SerializeDeleted(const DeletedMap &deleted) {
	auto peers = QJsonObject();
	for (const auto &[peerKey, messages] : deleted) {
		auto list = QJsonObject();
		for (const auto &[msgId, entry] : messages) {
			auto value = QJsonObject();
			value.insert(u"at"_q, qint64(entry.deletedAt));
			value.insert(u"layer"_q, entry.layer);
			value.insert(
				u"raw"_q,
				QString::fromLatin1(entry.raw.toBase64()));
			list.insert(QString::number(msgId), value);
		}
		if (!list.isEmpty()) {
			peers.insert(peerKey, list);
		}
	}
	auto object = QJsonObject();
	object.insert(u"version"_q, 1);
	object.insert(u"peers"_q, peers);
	return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

[[nodiscard]] QByteArray SerializeRaw(
		const std::map<RawKey, QByteArray> &raw) {
	// self -> peer -> msg -> base64.
	auto peers = std::map<uint64, std::map<uint64, QJsonObject>>();
	for (const auto &[key, bytes] : raw) {
		peers[std::get<0>(key)][std::get<1>(key)]
			[QString::number(std::get<2>(key))]
			= QString::fromLatin1(bytes.toBase64());
	}
	auto selfs = QJsonObject();
	for (const auto &[self, list] : peers) {
		auto peerObjects = QJsonObject();
		for (const auto &[peer, messages] : list) {
			peerObjects.insert(QString::number(peer), messages);
		}
		selfs.insert(QString::number(self), peerObjects);
	}
	auto object = QJsonObject();
	object.insert(u"version"_q, 1);
	object.insert(u"selfs"_q, selfs);
	return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

// Writes go one after another; a write older than the last one is skipped.
struct FileWriter {
	std::mutex mutex;
	std::atomic<int> generation = 0;
	int written = -1;
};

bool WriteFile(
		const std::shared_ptr<FileWriter> &writer,
		int generation,
		const QString &path,
		const QByteArray &bytes) {
	std::lock_guard<std::mutex> lock(writer->mutex);
	if (generation < writer->written) {
		return true;
	}
	writer->written = generation;
	auto file = QSaveFile(path);
	const auto opened = file.open(QIODevice::WriteOnly);
	if (opened) {
		file.write(bytes);
	}
	if (!opened || !file.commit()) {
		LOG(("BearGram: could not write %1: %2."
			).arg(path
			).arg(file.errorString()));
		return false;
	}
	return true;
}

[[nodiscard]] std::shared_ptr<FileWriter> LogWriter() {
	static const auto result = std::make_shared<FileWriter>();
	return result;
}

[[nodiscard]] std::shared_ptr<FileWriter> DeletedWriter() {
	static const auto result = std::make_shared<FileWriter>();
	return result;
}

void WriteRaw(bool async) {
	auto &state = Instance();
	if (!state.rawDirty) {
		return;
	}
	state.rawDirty = false;
	const auto writer = DeletedWriter();
	const auto generation = ++writer->generation;
	const auto path = RawPath();
	// Raw bytes are shared, the copy is only the map keys.
	auto snapshot = state.raw;
	if (!async) {
		WriteFile(writer, generation, path, SerializeRaw(snapshot));
		return;
	}
	crl::async([=, snapshot = std::move(snapshot)] {
		WriteFile(writer, generation, path, SerializeRaw(snapshot));
	});
}

[[nodiscard]] LogSnapshot MakeLogSnapshot() {
	const auto &state = Instance();
	return LogSnapshot{
		.selected = state.selected,
		.except = state.except,
		.edits = state.edits,
		.cleared = state.cleared,
	};
}

void WriteLog(bool async = true) {
	const auto writer = LogWriter();
	const auto generation = ++writer->generation;
	const auto path = LogPath();
	auto snapshot = MakeLogSnapshot();
	if (!async) {
		WriteFile(writer, generation, path, SerializeLog(snapshot));
		return;
	}
	crl::async([=, snapshot = std::move(snapshot)] {
		WriteFile(writer, generation, path, SerializeLog(snapshot));
	});
}

void WriteDeleted(bool async = true) {
	const auto writer = DeletedWriter();
	const auto generation = ++writer->generation;
	const auto path = DeletedPath();
	// Raw bytes are shared, the copy is only the maps.
	auto snapshot = Instance().deleted;
	if (!async) {
		WriteFile(writer, generation, path, SerializeDeleted(snapshot));
		return;
	}
	crl::async([=, snapshot = std::move(snapshot)] {
		WriteFile(writer, generation, path, SerializeDeleted(snapshot));
	});
}

// Both files are written as a whole, which takes long with many saved
// messages. Writing them on every deleted message or edit froze big chats
// (a mass deletion wrote the file hundreds of times), so the writes are
// joined and done once after a short delay, and before the app quits.
constexpr auto kWriteDelay = crl::time(1500);

struct PendingWrites {
	bool log = false;
	bool deleted = false;
	bool raw = false;
	base::Timer timer;
};

void FlushWrites();
void FlushWrites(bool async);

[[nodiscard]] PendingWrites &Pending() {
	static const auto result = [] {
		const auto pending = new PendingWrites();
		pending->timer.setCallback([] { FlushWrites(); });
		QObject::connect(
			QCoreApplication::instance(),
			&QCoreApplication::aboutToQuit,
			[] { FlushWrites(false); });
		return pending;
	}();
	return *result;
}

void FlushWrites(bool async) {
	auto &pending = Pending();
	pending.timer.cancel();
	if (base::take(pending.log)) {
		WriteLog(async);
	}
	if (base::take(pending.deleted)) {
		WriteDeleted(async);
	}
	if (base::take(pending.raw)) {
		WriteRaw(async);
	}
}

void FlushWrites() {
	FlushWrites(true);
}

void Save() {
	auto &pending = Pending();
	pending.log = true;
	if (!pending.timer.isActive()) {
		pending.timer.callOnce(kWriteDelay);
	}
}

void SaveDeleted() {
	auto &pending = Pending();
	pending.deleted = true;
	if (!pending.timer.isActive()) {
		pending.timer.callOnce(kWriteDelay);
	}
}

void SaveRaw() {
	auto &state = Instance();
	state.rawDirty = true;
	auto &pending = Pending();
	pending.raw = true;
	if (!pending.timer.isActive()) {
		pending.timer.callOnce(kWriteDelay);
	}
}

// Saves a full copy of the message that is about to be kept as deleted.
void SaveDeletedCopy(not_null<HistoryItem*> item) {
	auto &state = Instance();
	const auto peer = item->history()->peer;
	const auto i = state.raw.find(MakeRawKey(peer, item->id));
	const auto raw = (i != end(state.raw))
		? i->second
		: SerializeMessage(BuildFallbackMessage(item));
	state.deleted[PeerKey(peer)][int64(item->id.bare)] = DeletedEntry{
		.deletedAt = base::unixtime::now(),
		.layer = int(MTP::details::kCurrentLayer),
		.raw = raw,
	};
	SaveDeleted();
}

// Remembers the raw copies of every message that is loaded in the history
// right now. Called when logging gets turned on for a chat, so that already
// loaded messages get full copies too.
void BackfillLoaded(not_null<History*> history) {	auto &state = Instance();
	auto changed = false;
	for (const auto &block : history->blocks) {
		for (const auto &view : block->messages) {
			const auto item = view->data();
			if (!item->isRegular()) {
				continue;
			}
			const auto key = MakeRawKey(history->peer, item->id);
			if (state.raw.contains(key)) {
				continue;
			}
			const auto raw = SerializeMessage(BuildFallbackMessage(item));
			state.raw.emplace(key, raw);
			state.rawOrder.push_back(key);
			if (!peerIsChannel(history->peer->id)) {
				state.rawPeers[{
					std::get<0>(key),
					std::get<2>(key),
				}] = std::get<1>(key);
			}
			changed = true;
		}
	}
	if (changed) {
		while (state.rawOrder.size() > kRawCacheLimit) {
			const auto &old = state.rawOrder.front();
			const auto i = state.rawPeers.find({
				std::get<0>(old),
				std::get<2>(old),
			});
			if (i != end(state.rawPeers) && i->second == std::get<1>(old)) {
				state.rawPeers.erase(i);
			}
			state.raw.erase(old);
			state.rawOrder.pop_front();
		}
		SaveRaw();
	}
}

// Fetches a few pages of the chat history from the server into the raw
// cache, so that old messages get full copies before anything is deleted.
// The messages go through createItem -> RememberRaw and appear in the chat
// as usual, the pages are limited to keep this cheap.
void RequestHistoryBackfill(not_null<PeerData*> peer) {
	if (ModeFor(peer) == LogMode::Off) {
		return;
	}
	const auto history = peer->owner().history(peer);
	if (history->loadedAtTop() && history->isEmpty()) {
		return;
	}
	const auto session = &peer->session();
	constexpr auto kPages = 4;
	constexpr auto kPerPage = 100;
	auto pagesLeft = std::make_shared<int>(kPages);
	auto lastId = std::make_shared<MsgId>(MsgId());
	const auto request = std::make_shared<mtpRequestId>(0);
	const auto fetch = std::make_shared<Fn<void()>>();
	*fetch = [=] {
	  const auto offsetId = *lastId;
		const auto type = Data::Histories::RequestType::History;
		*request = history->owner().histories().sendRequest(
			history,
			type,
			[=](Fn<void()> finish) {
				return session->api().request(MTPmessages_GetHistory(
					peer->input(),
					MTP_int(offsetId.bare),
					MTP_int(0), // offset_date
					MTP_int(0), // add_offset
					MTP_int(kPerPage),
					MTP_int(0), // max_id
					MTP_int(0), // min_id
					MTP_long(0) // hash
				)).done([=](const MTPmessages_Messages &result) {
					*request = 0;
					auto messages = QVector<MTPMessage>();
					
					auto lowId = MsgId(0);

					result.match([&](const MTPDmessages_messagesNotModified&) {
					  }, [&](const auto& data) {
						history->owner().processUsers(data.vusers());
						history->owner().processChats(data.vchats());
						messages = data.vmessages().v;
						});

					  for (const auto& message : messages) {
						if (message.type() == mtpc_message) {
						  const auto id = IdFromMessage(message);
						  if (!lowId || id < lowId) {   // если !lowId не компилируется: lowId.bare == 0
							lowId = id;
						  }
						}
					  }

					// Going through History keeps the chat consistent:
					// everything new is remembered and shown as usual.
					history->addOlderSlice(messages);
					const auto reachedTop = messages.isEmpty()
						|| history->loadedAtTop();
					
					if (--*pagesLeft > 0 && !reachedTop && lowId.bare != 0) {
					  *lastId = lowId;
					  (*fetch)();
					}
						else {
						finish();
					}
				}).fail([=] {
					*request = 0;
					finish();
				}).send();
			});
	  };
	(*fetch)();
}

} // namespace

LogMode ModeFor(not_null<PeerData*> peer) {
	const auto &settings = Current();
	const auto mode = peer->isUser()
		? settings.logPrivateMode
		: settings.logGroupsMode;
	return static_cast<LogMode>(std::clamp(mode, 0, 2));
}

bool IsTracked(not_null<PeerData*> peer) {
	const auto &state = Instance();
	switch (ModeFor(peer)) {
	case LogMode::Selected:
		return state.selected.contains(PeerKey(peer));
	case LogMode::AllExcept:
		return !state.except.contains(PeerKey(peer));
	case LogMode::Off:
		return false;
	}
	return false;
}

bool ToggleTracked(not_null<PeerData*> peer) {
	auto &state = Instance();
	const auto key = PeerKey(peer);
	auto turnedOn = false;
	switch (ModeFor(peer)) {
	case LogMode::Selected:
		if (!state.selected.remove(key)) {
			state.selected.emplace(key);
			turnedOn = true;
		}
		break;
	case LogMode::AllExcept:
		if (!state.except.remove(key)) {
			state.except.emplace(key);
		} else {
			turnedOn = true;
		}
		break;
	case LogMode::Off:
		return false;
	}
	state.cleared.remove(key);
	state.cleared.remove(SelfClearedKey(key.section(':', 0, 0).toULongLong()));
	Save();
	if (turnedOn) {
		if (const auto history = peer->owner().historyLoaded(peer)) {
			BackfillLoaded(history);
		}
		RequestHistoryBackfill(peer);
	}
	return IsTracked(peer);
}

bool KeepDeleted(not_null<HistoryItem*> item) {
	if (!item->isRegular() || !IsTracked(item->history()->peer)) {
		return false;
	}
	auto &state = Instance();
	const auto peerKey = PeerKey(item->history()->peer);
	if (IsClearedSince(state, peerKey, base::unixtime::now())) {
		return false;
	}
	const auto key = ItemKey(item);
	if (state.kept.contains(key)) {
		return true;
	}
	state.kept.emplace(key);
	SaveDeletedCopy(item);
	item->history()->owner().requestItemViewRefresh(item);
	return true;
}

void RememberRaw(not_null<PeerData*> peer, const MTPMessage &message) {
	if (message.type() != mtpc_message || ModeFor(peer) == LogMode::Off) {
		return;
	}
	auto &state = Instance();
	const auto key = MakeRawKey(peer, IdFromMessage(message));
	const auto i = state.raw.find(key);
	if (i != end(state.raw)) {
		i->second = SerializeMessage(message);
		return;
	}
	state.raw.emplace(key, SerializeMessage(message));
	state.rawOrder.push_back(key);
	if (!peerIsChannel(peer->id)) {
		state.rawPeers[{ std::get<0>(key), std::get<2>(key) }]
			= std::get<1>(key);
	}
	while (state.rawOrder.size() > kRawCacheLimit) {
		const auto &old = state.rawOrder.front();
		const auto i = state.rawPeers.find({
			std::get<0>(old),
			std::get<2>(old),
		});
		if (i != end(state.rawPeers) && i->second == std::get<1>(old)) {
			state.rawPeers.erase(i);
		}
		state.raw.erase(old);
		state.rawOrder.pop_front();
	}
	SaveRaw();
}

void KeepDeletedById(
		not_null<Main::Session*> session,
		PeerId peerId,
		MsgId id) {
	auto &state = Instance();
	if (state.raw.empty()) {
		return;
	}
	const auto self = uint64(session->userId().bare);
	if (!peerId) {
		const auto i = state.rawPeers.find({ self, int64(id.bare) });
		if (i == end(state.rawPeers)) {
			return;
		}
		peerId = PeerId(i->second);
	}
	const auto peer = session->data().peerLoaded(peerId);
	if (!peer || !IsTracked(peer)) {
		return;
	}
	const auto peerKey = PeerKey(peer);
	if (IsClearedSince(state, peerKey, base::unixtime::now())) {
		return;
	}
	const auto i = state.raw.find(MakeRawKey(peer, id));
	if (i == end(state.raw)) {
		return;
	}
	auto &list = state.deleted[PeerKey(peer)];
	if (list.contains(int64(id.bare))) {
		return;
	}
	list[int64(id.bare)] = DeletedEntry{
		.deletedAt = base::unixtime::now(),
		.layer = int(MTP::details::kCurrentLayer),
		.raw = i->second,
	};
	state.kept.emplace(PeerKey(peer) + ':' + QString::number(id.bare));
	SaveDeleted();
}

void RestoreKept(not_null<History*> history) {
	auto slice = QVector<MTPMessage>();
	// InjectDeleted puts every kept message into an empty slice of a chat
	// that has nothing on the server.
	InjectDeleted(history, slice, true);
	if (!slice.isEmpty()) {
		if (!history->inChatList()) {
			history->addToChatList(0, history->owner().chatsListFor(history));
		}
		history->addOlderSlice(slice);
	}
}

void KeepHistory(not_null<History*> history) {
	const auto peer = history->peer;
	if (!IsTracked(peer)) {
		return;
	}
	auto &state = Instance();
	const auto peerKey = PeerKey(peer);
	if (IsClearedSince(state, peerKey, base::unixtime::now())) {
		return;
	}
	auto &list = state.deleted[peerKey];
	const auto now = base::unixtime::now();
	const auto layer = int(MTP::details::kCurrentLayer);
	auto changed = false;

	// The messages on screen and around it.
	for (const auto &block : history->blocks) {
		for (const auto &view : block->messages) {
			const auto item = view->data();
			const auto id = int64(item->id.bare);
			if (!item->isRegular() || list.contains(id)) {
				continue;
			}
			const auto i = state.raw.find(MakeRawKey(peer, item->id));
			list[id] = DeletedEntry{
				.deletedAt = now,
				.layer = layer,
				.raw = (i != end(state.raw))
					? i->second
					: SerializeMessage(BuildFallbackMessage(item)),
			};
			state.kept.emplace(peerKey + ':' + QString::number(id));
			changed = true;
		}
	}

	// The messages received earlier in this session, already unloaded.
	const auto self = uint64(peer->session().userId().bare);
	const auto bare = uint64(peer->id.value);
	for (auto i = state.raw.lower_bound(
			RawKey{ self, bare, std::numeric_limits<int64>::min() })
		; i != end(state.raw)
			&& std::get<0>(i->first) == self
			&& std::get<1>(i->first) == bare
		; ++i) {
		const auto id = std::get<2>(i->first);
		if (list.contains(id)) {
			continue;
		}
		list[id] = DeletedEntry{
			.deletedAt = now,
			.layer = layer,
			.raw = i->second,
		};
		state.kept.emplace(peerKey + ':' + QString::number(id));
		changed = true;
	}
	if (list.empty()) {
		state.deleted.erase(peerKey);
	}
	if (changed) {
		SaveDeleted();
	}
}

void InjectDeleted(
		not_null<History*> history,
		QVector<MTPMessage> &slice,
		bool older) {
	auto &state = Instance();
	if (state.deleted.empty()) {
		return;
	}
	const auto peer = history->peer;
	const auto peerKey = PeerKey(peer);
	if (!IsTracked(peer)) {
		return;
	}
	const auto i = state.deleted.find(peerKey);
	if (i == end(state.deleted) || i->second.empty()) {
		return;
	}

	// The range of ids that this slice fills in the history.
	constexpr auto kMax = std::numeric_limits<int64>::max();
	auto sliceMin = kMax;
	auto sliceMax = int64(0);
	auto present = base::flat_set<int64>();
	for (const auto &message : slice) {
		const auto id = int64(IdFromMessage(message).bare);
		present.emplace(id);
		sliceMin = std::min(sliceMin, id);
		sliceMax = std::max(sliceMax, id);
	}
	const auto empty = slice.isEmpty();
	const auto historyEmpty = history->isEmpty();
	auto from = int64(0);
	auto till = int64(-1); // Both inclusive.
	if (empty && historyEmpty) {
		// Nothing on the server at all (the chat was deleted or cleared):
		// everything that was kept goes back.
		from = 0;
		till = kMax;
	} else if (older) {
		// An empty older slice means the beginning of the chat was reached.
		from = empty ? 0 : sliceMin;
		till = !historyEmpty
			? (int64(history->minMsgId().bare) - 1)
			: history->loadedAtBottom()
			? kMax
			: sliceMax;
	} else {
		// An empty newer slice means the end of the chat was reached.
		from = !historyEmpty
			? (int64(history->maxMsgId().bare) + 1)
			: sliceMin;
		till = empty ? kMax : sliceMax;
	}
	if (from > till) {
		return;
	}

	auto added = false;
	for (auto j = i->second.lower_bound(from)
		; j != end(i->second) && j->first <= till
		; ++j) {
		if (present.contains(j->first)
			|| history->owner().message(peer, MsgId(j->first))) {
			continue;
		}
		// Saved before the wipe: it must not come back.
		if (IsClearedSince(state, peerKey, j->second.deletedAt)) {
			continue;
		}
		auto message = ParseMessage(j->second.raw);
		if (!message || IdFromMessage(*message).bare != j->first) {
			LOG(("BearGram: could not restore a deleted message %1 "
				"(saved with layer %2)."
				).arg(j->first
				).arg(j->second.layer));
			continue;
		}
		slice.push_back(std::move(*message));
		added = true;
	}
	if (added) {
		// Slices come sorted from the newest message to the oldest.
		std::stable_sort(slice.begin(), slice.end(), [](
				const MTPMessage &a,
				const MTPMessage &b) {
			return IdFromMessage(a) > IdFromMessage(b);
		});
	}
}

bool IsKeptDeleted(not_null<const HistoryItem*> item) {
	const auto &state = Instance();
	return !state.kept.empty() && state.kept.contains(ItemKey(item));
}

void RecordEdit(not_null<HistoryItem*> item, const QString &newText) {
	if (!item->isRegular() || !IsTracked(item->history()->peer)) {
		return;
	}
	const auto oldText = item->originalText().text;
	if (oldText.isEmpty() || oldText == newText) {
		return;
	}
	Instance().edits[ItemKey(item)].push_back({
		.date = base::unixtime::now(),
		.text = oldText,
	});
	Save();
}

void AddEditHistoryAction(
		not_null<Ui::PopupMenu*> menu,
		not_null<HistoryItem*> item,
		std::shared_ptr<Ui::Show> show) {
	const auto &state = Instance();
	const auto i = state.edits.find(ItemKey(item));
	if (!show || i == end(state.edits) || i->second.empty()) {
		return;
	}
	const auto versions = i->second;
	const auto now = item->originalText().text;
	menu->addAction(u"История правок"_q, [=] {
		show->show(Box([=](not_null<Ui::GenericBox*> box) {
			box->setTitle(rpl::single(u"История правок"_q));
			box->setWidth(st::boxWideWidth * 3 / 2);
			box->setMaxHeight(st::boxMaxListHeight * 3 / 2);
			auto text = TextWithEntities();
			const auto addVersion = [&](const QString &title, const QString &body) {
				if (!text.text.isEmpty()) {
					text.append(u"\n\n"_q);
				}
				text.append(Ui::Text::Bold(title)).append(u"\n"_q).append(body);
			};
			for (const auto &version : versions) {
				addVersion(
					u"До "_q + langDateTime(base::unixtime::parse(version.date)),
					version.text);
			}
			addVersion(u"Сейчас"_q, now);
			const auto label = box->addRow(object_ptr<Ui::FlatLabel>(
				box,
				st::boxLabel));
			label->setMarkedText(text);
			label->setSelectable(true);
			box->addButton(tr::lng_close(), [=] { box->closeBox(); });
		}));
	}, &st::menuIconEdit);
}

void ForgetPeer(not_null<PeerData*> peer) {
	auto &state = Instance();
	const auto prefix = PeerKey(peer) + ':';
	const auto self = uint64(peer->session().userId().bare);
	const auto bare = uint64(peer->id.value);
	auto changed = false;
	for (auto i = begin(state.edits); i != end(state.edits);) {
		if (i->first.startsWith(prefix)) {
			i = state.edits.erase(i);
			changed = true;
		} else {
			++i;
		}
	}
	for (auto i = begin(state.kept); i != end(state.kept);) {
		if (i->startsWith(prefix)) {
			i = state.kept.erase(i);
		} else {
			++i;
		}
	}
	auto rawErased = false;
	for (auto i = state.raw.lower_bound(
			RawKey{ self, bare, std::numeric_limits<int64>::min() })
		; i != end(state.raw)
			&& std::get<0>(i->first) == self
			&& std::get<1>(i->first) == bare
		;) {
		i = state.raw.erase(i);
		rawErased = true;
	}
	state.rawOrder.erase(
		std::remove_if(
			begin(state.rawOrder),
			end(state.rawOrder),
			[&](const RawKey &key) {
				return (std::get<0>(key) == self)
					&& (std::get<1>(key) == bare);
			}),
		end(state.rawOrder));
	for (auto i = begin(state.rawPeers); i != end(state.rawPeers);) {
		if ((i->first.first == self) && (i->second == bare)) {
			i = state.rawPeers.erase(i);
		} else {
			++i;
		}
	}
	if (rawErased) {
		SaveRaw();
	}
	if (changed) {
		Save();
	}
	if (state.deleted.erase(PeerKey(peer)) > 0) {
		SaveDeleted();
	}
	state.cleared[PeerKey(peer)] = base::unixtime::now();
	Save();
	FlushWrites(false);
}

int64 SavedSize(not_null<PeerData*> peer) {
	const auto &state = Instance();
	auto result = int64(0);
	const auto peerKey = PeerKey(peer);
	if (const auto i = state.deleted.find(peerKey); i != end(state.deleted)) {
		for (const auto &[id, entry] : i->second) {
			result += entry.raw.size();
		}
	}
	const auto prefix = peerKey + ':';
	for (auto i = state.edits.lower_bound(prefix)
		; i != end(state.edits) && i->first.startsWith(prefix)
		; ++i) {
		for (const auto &version : i->second) {
			result += version.text.toUtf8().size();
		}
	}
	return result;
}

bool HasExportData(not_null<PeerData*> peer) {
	auto &state = Instance();
	const auto peerKey = PeerKey(peer);
	if (state.deleted.contains(peerKey)) {
		return true;
	}
	const auto prefix = peerKey + ':';
	for (auto i = state.edits.lower_bound(prefix)
		; i != end(state.edits) && i->first.startsWith(prefix)
		; ++i) {
		return true;
	}
	const auto self = uint64(peer->session().userId().bare);
	const auto bare = uint64(peer->id.value);
	const auto i = state.raw.lower_bound(
		RawKey{ self, bare, std::numeric_limits<int64>::min() });
	return i != end(state.raw)
		&& std::get<0>(i->first) == self
		&& std::get<1>(i->first) == bare;
}

void ClearPeer(not_null<PeerData*> peer) {
	auto &state = Instance();
	const auto prefix = PeerKey(peer) + ':';
	auto ids = std::vector<MsgId>();
	for (const auto &key : state.kept) {
		if (key.startsWith(prefix)) {
			ids.push_back(MsgId(key.mid(prefix.size()).toLongLong()));
		}
	}
	ForgetPeer(peer);
	auto toDestroy = std::vector<not_null<HistoryItem*>>();
	for (const auto id : ids) {
		if (const auto item = peer->owner().message(peer, id)) {
			toDestroy.push_back(item);
		}
	}
	for (const auto &item : toDestroy) {
		item->destroy();
	}
	// KeepHistory may have re-saved copies during the destroys; wipe them
	// again before the final flush.
	state.deleted.erase(PeerKey(peer));
	for (auto i = begin(state.kept); i != end(state.kept);) {
		if (i->startsWith(prefix)) {
			i = state.kept.erase(i);
		} else {
			++i;
		}
	}
	FlushWrites(false);
}

void ClearAll() {
	auto &state = Instance();
	const auto kept = base::take(state.kept);
	state.edits.clear();
	state.deleted.clear();
	state.raw.clear();
	state.rawOrder.clear();
	state.rawPeers.clear();
	state.rawDirty = true;
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		if (!account->sessionExists()) {
			continue;
		}
		state.cleared[
			SelfClearedKey(uint64(account->session().userId().bare))
		] = base::unixtime::now();
	}
	Save();
	SaveDeleted();
	FlushWrites(false);
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		if (!account->sessionExists()) {
			continue;
		}
		auto &session = account->session();
		const auto self = QString::number(session.userId().bare) + ':';
		auto toDestroy = std::vector<not_null<HistoryItem*>>();
		for (const auto &key : kept) {
			if (!key.startsWith(self)) {
				continue;
			}
			const auto parts = key.split(':');
			if (parts.size() != 3) {
				continue;
			}
			const auto peerId = PeerId(parts[1].toULongLong());
			const auto msgId = MsgId(parts[2].toLongLong());
			if (const auto item = session.data().message(peerId, msgId)) {
				toDestroy.push_back(item);
			}
		}
		for (const auto &item : toDestroy) {
			item->destroy();
		}
	}
	state.deleted.clear();
	state.kept.clear();
	state.raw.clear();
	state.rawOrder.clear();
	state.rawPeers.clear();
	state.rawDirty = true;
	FlushWrites(false);
}

[[nodiscard]] QString PeerName(not_null<PeerData*> peer) {
	return peer->name();
}

QByteArray ExportPeer(not_null<PeerData*> peer) {
	const auto &state = Instance();
	const auto peerKey = PeerKey(peer);
	const auto self = uint64(peer->session().userId().bare);
	const auto bare = uint64(peer->id.value);
	auto messages = QJsonArray();
	const auto deletedIt = state.deleted.find(peerKey);
	if (deletedIt != end(state.deleted)) {
		for (const auto &[id, entry] : deletedIt->second) {
			auto value = QJsonObject();
			value.insert(u"at"_q, qint64(entry.deletedAt));
			value.insert(u"layer"_q, entry.layer);
			value.insert(u"deleted"_q, true);
			value.insert(
				u"raw"_q,
				QString::fromLatin1(entry.raw.toBase64()));
			messages.push_back(value);
		}
	}
	for (auto i = state.raw.lower_bound(
			RawKey{ self, bare, std::numeric_limits<int64>::min() })
		; i != end(state.raw)
			&& std::get<0>(i->first) == self
			&& std::get<1>(i->first) == bare
		; ++i) {
		const auto id = std::get<2>(i->first);
		if (deletedIt != end(state.deleted)
			&& deletedIt->second.contains(id)) {
			continue;
		}
		auto value = QJsonObject();
		value.insert(u"layer"_q, int(MTP::details::kCurrentLayer));
		value.insert(u"deleted"_q, false);
		value.insert(
			u"raw"_q,
			QString::fromLatin1(i->second.toBase64()));
		messages.push_back(value);
	}
	auto edits = QJsonObject();
	const auto prefix = peerKey + ':';
	for (auto i = state.edits.lower_bound(prefix)
		; i != end(state.edits) && i->first.startsWith(prefix)
		; ++i) {
		const auto id = i->first.mid(prefix.size());
		auto list = QJsonArray();
		for (const auto &version : i->second) {
			auto entry = QJsonObject();
			entry.insert(u"date"_q, qint64(version.date));
			entry.insert(u"text"_q, version.text);
			list.push_back(entry);
		}
		edits.insert(id, list);
	}
	auto object = QJsonObject();
	object.insert(u"version"_q, 1);
	object.insert(u"kind"_q, u"beargram-chat-log"_q);
	object.insert(u"self"_q, qint64(peer->session().userId().bare));
	object.insert(u"peer"_q, qint64(peer->id.value));
	object.insert(u"name"_q, PeerName(peer));
	object.insert(u"messages"_q, messages);
	object.insert(u"edits"_q, edits);
	return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QString ExportSuggestedName(not_null<PeerData*> peer) {
	const auto stamp = QDateTime::currentDateTime().toString(
		u"yyyy-MM-dd_HH-mm"_q);
	auto safe = PeerName(peer);
	safe.remove(QRegularExpression(u"[^\\p{L}\\p{N}_ -]"_q));
	safe = safe.trimmed();
	if (safe.isEmpty()) {
		safe = u"chat"_q;
	}
	return u"beargram_%1_%2.json"_q.arg(safe, stamp);
}

bool ImportPeer(
		not_null<Main::Session*> session,
		const QByteArray &content) {
	const auto object = QJsonDocument::fromJson(content).object();
	if (object.value(u"kind"_q).toString() != u"beargram-chat-log"_q) {
		return false;
	}
	const auto self = qint64(session->userId().bare);
	const auto peerValue = object.value(u"peer"_q);
	if (object.value(u"self"_q).toInteger() != self
		|| !peerValue.isDouble()) {
		return false;
	}
	const auto peerId = PeerId(peerValue.toInteger());
	const auto peer = session->data().peerLoaded(peerId);
	if (!peer) {
		return false;
	}
	auto &state = Instance();
	const auto peerKey = PeerKey(peer);
	auto &list = state.deleted[peerKey];
	auto imported = 0;
	auto rawChanged = false;
	for (const auto &value : object.value(u"messages"_q).toArray()) {
		const auto entry = value.toObject();
		const auto raw = QByteArray::fromBase64(
			entry.value(u"raw"_q).toString().toLatin1());
		if (raw.isEmpty()) {
			continue;
		}
		const auto message = ParseMessage(raw);
		if (!message) {
			continue;
		}
		const auto id = int64(IdFromMessage(*message).bare);
		if (!id) {
			continue;
		}
		const auto deleted = entry.value(u"deleted"_q).toBool(true);
		if (deleted) {
			list[id] = DeletedEntry{
				.deletedAt = TimeId(entry.value(u"at"_q).toInteger()),
				.layer = int(entry.value(u"layer"_q).toInt()),
				.raw = raw,
			};
		} else {
			const auto key = RawKey{
				uint64(session->userId().bare),
				uint64(peer->id.value),
				id,
			};
			if (const auto i = state.raw.find(key); i != end(state.raw)) {
				i->second = raw;
			} else {
				state.raw.emplace(key, raw);
				state.rawOrder.push_back(key);
				if (!peerIsChannel(peer->id)) {
					state.rawPeers[{
						std::get<0>(key),
						std::get<2>(key),
					}] = std::get<1>(key);
				}
			}
			rawChanged = true;
		}
		state.kept.emplace(peerKey + ':' + QString::number(id));
		++imported;
	}
	if (rawChanged) {
		state.rawDirty = true;
		SaveRaw();
	}
	const auto edits = object.value(u"edits"_q).toObject();
	for (auto i = edits.begin(); i != edits.end(); ++i) {
		const auto key = peerKey + ':' + i.key();
		auto &versions = state.edits[key];
		for (const auto &value : i.value().toArray()) {
			const auto entry = value.toObject();
			versions.push_back({
				.date = TimeId(entry.value(u"date"_q).toInteger()),
				.text = entry.value(u"text"_q).toString(),
			});
		}
	}
	Save();
	SaveDeleted();
	return imported > 0;
}

} // namespace BearGram
