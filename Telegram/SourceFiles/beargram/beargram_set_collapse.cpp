/*
This file is part of BearGram, a personal build of Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "beargram/beargram_set_collapse.h"

#include "settings.h"

#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>

namespace BearGram::SetCollapse {
namespace {

struct State {
	bool loaded = false;
	QSet<QString> collapsedStickers;
	QSet<QString> expandedEmoji;
};

[[nodiscard]] QString SettingsPath() {
	return cWorkingDir() + u"tdata/beargram.json"_q;
}

[[nodiscard]] QJsonObject ReadObject() {
	auto file = QFile(SettingsPath());
	return file.open(QIODevice::ReadOnly)
		? QJsonDocument::fromJson(file.readAll()).object()
		: QJsonObject();
}

[[nodiscard]] QSet<QString> ReadList(
		const QJsonObject &root,
		const QString &key) {
	auto result = QSet<QString>();
	for (const auto &value : root.value(key).toArray()) {
		result.insert(value.toString());
	}
	return result;
}

void Load(State &state) {
	state.loaded = true;
	const auto root = ReadObject();
	state.collapsedStickers = ReadList(root, u"collapsedStickerSets"_q);
	state.expandedEmoji = ReadList(root, u"expandedEmojiSets"_q);
}

[[nodiscard]] State &Instance() {
	static auto result = State();
	return result;
}

void WriteList(
		QJsonObject &root,
		const QString &key,
		const QSet<QString> &set) {
	auto array = QJsonArray();
	for (const auto &id : set) {
		array.push_back(id);
	}
	root.insert(key, array);
}

void Save(State &state) {
	// The rest of the settings file stays as it is.
	auto root = ReadObject();
	WriteList(root, u"collapsedStickerSets"_q, state.collapsedStickers);
	WriteList(root, u"expandedEmojiSets"_q, state.expandedEmoji);
	auto file = QSaveFile(SettingsPath());
	if (file.open(QIODevice::WriteOnly)) {
		file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
		file.commit();
	}
}

[[nodiscard]] QString Key(uint64 setId) {
	return QString::number(setId);

}

void Update(
		QSet<QString> &set,
		uint64 setId,
		bool value) {
	auto &state = Instance();
	if (!state.loaded) {
		Load(state);
	}
	if (value) {
		set.insert(Key(setId));
	} else if (!set.remove(Key(setId))) {
		return;
	}
	Save(state);
}

} // namespace

bool StickerCollapsed(uint64 setId) {
	auto &state = Instance();
	if (!state.loaded) {
		Load(state);
	}
	return state.collapsedStickers.contains(Key(setId));
}

void SetStickerCollapsed(uint64 setId, bool collapsed) {
	Update(Instance().collapsedStickers, setId, collapsed);
}

bool EmojiExpanded(uint64 setId) {
	auto &state = Instance();
	if (!state.loaded) {
		Load(state);
	}
	return state.expandedEmoji.contains(Key(setId));
}

void SetEmojiExpanded(uint64 setId, bool expanded) {
	Update(Instance().expandedEmoji, setId, expanded);
}

} // namespace BearGram::SetCollapse
