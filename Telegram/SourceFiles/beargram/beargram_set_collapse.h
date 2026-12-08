/*
This file is part of BearGram, a personal build of Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QSet>

namespace BearGram::SetCollapse {

// Sticker sets are expanded by default, so the stored
// list holds the collapsed ones.
[[nodiscard]] bool StickerCollapsed(uint64 setId);
void SetStickerCollapsed(uint64 setId, bool collapsed);

// Custom emoji sets are collapsed by default, so the stored
// list holds the expanded ones.
[[nodiscard]] bool EmojiExpanded(uint64 setId);
void SetEmojiExpanded(uint64 setId, bool expanded);

} // namespace BearGram::SetCollapse
