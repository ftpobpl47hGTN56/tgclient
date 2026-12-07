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
};

inline constexpr auto kMaxAccountsLimit = 100;

[[nodiscard]] const Settings &Current();
void Update(Fn<void(Settings&)> change);
[[nodiscard]] rpl::producer<> Changes();

} // namespace BearGram
