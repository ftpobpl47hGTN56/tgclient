/*
This file is part of BearGram, a personal build of Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "rpl/producer.h"

namespace BearGram {

struct Settings {
	bool collapseLongMessages = true;
	int collapseAfterLines = 20;
	int collapsedPreviewLines = 6;
	bool hideBlockedUsers = true;
	bool hideAdPosts = true;
	bool hideNoCommentsPosts = true;
	bool hideSponsored = false;
	bool hideStories = true;
	int maxAccounts = 100;
	// Deleted messages logger, see BearGram::LogMode.
	int logPrivateMode = 1;
	int logGroupsMode = 1;
	// Periodic check of GitHub Releases, see beargram_updates.h.
	bool checkUpdates = true;
	// Stickers / emoji / GIF panel manual size, 0 keeps the default.
	int panelWidth = 0;
	int panelHeight = 0;
	// Reactions selector manual size, 0 keeps the default.
	int reactionsPanelWidth = 0;
	int reactionsPanelHeight = 0;
	// Tabbed panel scrollbar thickness, 7px is the Telegram default.
	int scrollbarWidth = 7;
};

inline constexpr auto kMaxAccountsLimit = 100;
inline constexpr auto kPanelMinWidth = 250;
inline constexpr auto kPanelMaxWidth = 950;
inline constexpr auto kPanelMinHeight = 250;
inline constexpr auto kPanelMaxHeight = 950;
inline constexpr auto kScrollbarMinWidth = 10;
inline constexpr auto kScrollbarMaxWidth = 50;

[[nodiscard]] int ClampedPanelWidth(int value);
[[nodiscard]] int ClampedPanelHeight(int value);
[[nodiscard]] int ClampedScrollbarWidth(int value);
[[nodiscard]] const Settings &Current();
// BearGram panel scrollbar width, 7px is the Telegram default.
[[nodiscard]] int PanelScrollbarWidth();
void Update(Fn<void(Settings&)> change);
[[nodiscard]] rpl::producer<> Changes();

} // namespace BearGram
