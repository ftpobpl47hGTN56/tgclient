/*
This file is part of BearGram, a personal build of Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "beargram/beargram_settings.h"

#include "settings.h"
#include "rpl/event_stream.h"

#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>

namespace BearGram {
namespace {

constexpr auto kMinLines = 3;
constexpr auto kMaxLines = 200;

[[nodiscard]] QString SettingsPath() {
	return cWorkingDir() + u"tdata/beargram.json"_q;
}

[[nodiscard]] Settings Load() {
	auto result = Settings();
	auto file = QFile(SettingsPath());
	if (!file.open(QIODevice::ReadOnly)) {
		return result;
	}
	const auto object = QJsonDocument::fromJson(file.readAll()).object();
	const auto readInt = [&](const QString &key, int fallback) {
		const auto value = object.value(key).toInt(fallback);
		return std::clamp(value, kMinLines, kMaxLines);
	};
	result.collapseLongMessages = object.value(
		u"collapseLongMessages"_q).toBool(result.collapseLongMessages);
	result.hideBlockedUsers = object.value(
		u"hideBlockedUsers"_q).toBool(result.hideBlockedUsers);
	result.hideAdPosts = object.value(
		u"hideAdPosts"_q).toBool(result.hideAdPosts);
	result.hideNoCommentsPosts = object.value(
		u"hideNoCommentsPosts"_q).toBool(result.hideNoCommentsPosts);
	result.collapseAfterLines = readInt(
		u"collapseAfterLines"_q,
		result.collapseAfterLines);
	result.collapsedPreviewLines = readInt(
		u"collapsedPreviewLines"_q,
		result.collapsedPreviewLines);
	result.hideSponsored = object.value(
		u"hideSponsored"_q).toBool(result.hideSponsored);
	result.hideStories = object.value(
		u"hideStories"_q).toBool(result.hideStories);
	result.maxAccounts = std::clamp(
		object.value(u"maxAccounts"_q).toInt(result.maxAccounts),
		1,
		kMaxAccountsLimit);
	result.logPrivateMode = std::clamp(
		object.value(u"logPrivateMode"_q).toInt(result.logPrivateMode),
		0,
		2);
	result.logGroupsMode = std::clamp(
		object.value(u"logGroupsMode"_q).toInt(result.logGroupsMode),
		0,
		2);
	result.checkUpdates = object.value(
		u"checkUpdates"_q).toBool(result.checkUpdates);
	result.panelWidth = ClampedPanelWidth(object.value(
		u"panelWidth"_q).toInt(result.panelWidth));
	result.panelHeight = ClampedPanelHeight(object.value(
		u"panelHeight"_q).toInt(result.panelHeight));
	result.reactionsPanelWidth = ClampedPanelWidth(object.value(
		u"reactionsPanelWidth"_q).toInt(result.reactionsPanelWidth));
	result.reactionsPanelHeight = ClampedPanelHeight(object.value(
		u"reactionsPanelHeight"_q).toInt(result.reactionsPanelHeight));
	result.scrollbarWidth = ClampedScrollbarWidth(object.value(
		u"scrollbarWidth"_q).toInt(result.scrollbarWidth));
	return result;
}

void Save(const Settings &settings) {
	// Other parts of BearGram keep their own keys here (pinned chats),
	// they are left as they are.
	auto object = [] {
		auto file = QFile(SettingsPath());
		return file.open(QIODevice::ReadOnly)
			? QJsonDocument::fromJson(file.readAll()).object()
			: QJsonObject();
	}();
	object.insert(u"collapseLongMessages"_q, settings.collapseLongMessages);
	object.insert(u"collapseAfterLines"_q, settings.collapseAfterLines);
	object.insert(u"hideBlockedUsers"_q, settings.hideBlockedUsers);
	object.insert(u"hideAdPosts"_q, settings.hideAdPosts);
	object.insert(u"hideNoCommentsPosts"_q, settings.hideNoCommentsPosts);
	object.insert(
		u"collapsedPreviewLines"_q,
		settings.collapsedPreviewLines);
	object.insert(u"hideSponsored"_q, settings.hideSponsored);
	object.insert(u"hideStories"_q, settings.hideStories);
	object.insert(u"maxAccounts"_q, settings.maxAccounts);
	object.insert(u"logPrivateMode"_q, settings.logPrivateMode);
	object.insert(u"logGroupsMode"_q, settings.logGroupsMode);
	object.insert(u"checkUpdates"_q, settings.checkUpdates);
	object.insert(u"panelWidth"_q, settings.panelWidth);
	object.insert(u"panelHeight"_q, settings.panelHeight);
	object.insert(u"reactionsPanelWidth"_q, settings.reactionsPanelWidth);
	object.insert(u"reactionsPanelHeight"_q, settings.reactionsPanelHeight);
	object.insert(u"scrollbarWidth"_q, settings.scrollbarWidth);
	auto file = QFile(SettingsPath());
	if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		file.write(QJsonDocument(object).toJson(QJsonDocument::Indented));
	}
}

[[nodiscard]] Settings &Instance() {
	static auto instance = Load();
	return instance;
}

[[nodiscard]] rpl::event_stream<> &ChangesStream() {
	static rpl::event_stream<> stream;
	return stream;
}

} // namespace

int ClampedPanelWidth(int value) {
	return (value <= 0)
		? 0
		: std::clamp(value, kPanelMinWidth, kPanelMaxWidth);
}

int ClampedPanelHeight(int value) {
	return (value <= 0)
		? 0
		: std::clamp(value, kPanelMinHeight, kPanelMaxHeight);
}

int ClampedScrollbarWidth(int value) {
	return std::clamp(value, kScrollbarMinWidth, kScrollbarMaxWidth);
}

int PanelScrollbarWidth() {
	return ClampedScrollbarWidth(Current().scrollbarWidth);
}

const Settings &Current() {
	return Instance();
}

void Update(Fn<void(Settings&)> change) {
	auto &settings = Instance();
	change(settings);
	settings.collapsedPreviewLines = std::min(
		settings.collapsedPreviewLines,
		settings.collapseAfterLines);
	Save(settings);
	ChangesStream().fire({});
}

rpl::producer<> Changes() {
	return ChangesStream().events();
}

} // namespace BearGram
