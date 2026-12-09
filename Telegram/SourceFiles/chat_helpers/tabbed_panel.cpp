/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "chat_helpers/tabbed_panel.h"

#include "ui/widgets/shadow.h"
#include "ui/image/image_prepare.h"
#include "ui/ui_utility.h"
#include "beargram/beargram_settings.h"
#include "chat_helpers/tabbed_selector.h"
#include "window/window_session_controller.h"
#include "main/main_session.h"
#include "data/data_session.h"
#include "data/stickers/data_stickers.h"
#include "core/application.h"
#include "base/options.h"
#include "styles/style_chat_helpers.h"

namespace ChatHelpers {
  namespace {

	constexpr auto kHideTimeoutMs = 300;
	constexpr auto kDelayedHideTimeoutMs = 3000;
	// BearGram: thickness of the invisible resize strips at the panel edges.
	constexpr auto kResizeEdgeSize = 12;

	base::options::toggle TabbedPanelShowOnClick({
		.id = kOptionTabbedPanelShowOnClick,
		.name = "Show tabbed panel by click",
		.description = "Show Emoji / Stickers / GIFs panel only after a click.",
	  });

  } // namespace


  const char kOptionTabbedPanelShowOnClick[] = "tabbed-panel-show-on-click";

  bool ShowPanelOnClick() {
	return TabbedPanelShowOnClick.value();
  }

  // BearGram: an invisible strip along a panel edge that resizes the panel
  // while dragged. Horizontal strips change the height, vertical change the
  // width, the corner one changes both.
  class TabbedPanel::ResizeHandle final : public Ui::RpWidget {
  public:
	enum class Kind {
	  Top,
	  Left,
	  TopLeftCorner,
	  BottomLeftCorner,
	};

	ResizeHandle(not_null<TabbedPanel*> parent, Kind kind)
	  : RpWidget(parent)
	  , _panel(parent)
	  , _kind(kind) {
	  setCursor(cursorForKind(kind));
	  setAttribute(Qt::WA_Hover);
	}

	void setKind(Kind kind) {
	  if (_kind != kind) {
		_kind = kind;
		setCursor(cursorForKind(kind));
	  }
	}

	void place(int innerWidth, int innerHeight, int left, int top) {
	  const auto edge = kResizeEdgeSize;
	  if (_kind == Kind::Top) {
		setGeometry(left, top, innerWidth, edge);
	  }
	  else if (_kind == Kind::Left) {
		setGeometry(left, top, edge, innerHeight);
	  }
	  else {
		setGeometry(left, top, edge, std::min(innerHeight, edge * 4));
	  }
	  raise();
	}

  protected:
	void paintEvent(QPaintEvent* e) override {
	  if (!underMouse() && !_dragging) {
		return;
	  }
	  auto p = QPainter(this);
	  p.setOpacity(_dragging ? 0.6 : 0.3);
	  p.fillRect(rect(), st::emojiPanHover);
	}

	void enterEventHook(QEnterEvent* e) override {
	  update();
	}

	void leaveEventHook(QEvent* e) override {
	  update();
	}

	void mousePressEvent(QMouseEvent* e) override {
	  if (e->button() != Qt::LeftButton) {
		return;
	  }
	  _dragging = true;
	  _startGlobal = e->globalPosition().toPoint();
	  _startSize = _panel->size();
	  _startManualWidth = _panel->_manualWidth;
	  _startManualHeight = _panel->_manualHeight;
	  update();
	}

	void mouseMoveEvent(QMouseEvent* e) override {
	  if (!_dragging) {
		return;
	  }
	  const auto delta = e->globalPosition().toPoint() - _startGlobal;
	  auto newWidth = _startSize.width();
	  auto newHeight = _startSize.height();
	  if (_kind != Kind::Top) {
		newWidth = _startSize.width() - delta.x();
	  }
	  if (_kind != Kind::Left) {
		// Dropdown: top is fixed, handle is at the bottom (drag down
		// grows). Otherwise bottom is fixed, handle is at the top
		// (drag up grows).
		newHeight = _panel->_dropDown
		  ? (_startSize.height() + delta.y())
		  : (_startSize.height() - delta.y());
	  }
	  _panel->_manualWidth = (_kind != Kind::Top)
		? std::max(
		  newWidth
		  - _panel->innerPadding().left()
		  - _panel->innerPadding().right(),
		  BearGram::kPanelMinWidth)
		: _startManualWidth;
	  _panel->_manualHeight = (_kind != Kind::Left)
		? std::max(
		  newHeight
		  - _panel->innerPadding().top()
		  - _panel->innerPadding().bottom(),
		  BearGram::kPanelMinHeight)
		: _startManualHeight;
	  _panel->applyManualSize();
	}

	void mouseReleaseEvent(QMouseEvent* e) override {
	  if (e->button() != Qt::LeftButton) {
		return;
	  }
	  if (base::take(_dragging)) {
		_panel->saveManualSize();
		update();
	  }
	}

  private:
	[[nodiscard]] static style::cursor cursorForKind(Kind kind) {
	  return (kind == Kind::Top)
		? style::cur_sizever
		: (kind == Kind::Left)
		? style::cur_sizehor
		: (kind == Kind::TopLeftCorner)
		? style::cur_sizefdiag
		: style::cur_sizebdiag;
	}

	not_null<TabbedPanel*> _panel;
	Kind _kind = Kind::Top;
	QPoint _startGlobal;
	QSize _startSize;
	int _startManualWidth = 0;
	int _startManualHeight = 0;
	bool _dragging = false;

  };

  TabbedPanel::TabbedPanel(
	QWidget* parent,
	not_null<Window::SessionController*> controller,
	not_null<TabbedSelector*> selector)
	: TabbedPanel(parent, {
		.regularWindow = controller,
		.nonOwnedSelector = selector,
	  }) {
  }

  TabbedPanel::TabbedPanel(
	QWidget* parent,
	not_null<Window::SessionController*> controller,
	object_ptr<TabbedSelector> selector)
	: TabbedPanel(parent, {
		.regularWindow = controller,
		.ownedSelector = std::move(selector),
	  }) {
  }

  TabbedPanel::TabbedPanel(
	QWidget* parent,
	TabbedPanelDescriptor&& descriptor)
	: RpWidget(parent)
	, _regularWindow(descriptor.regularWindow)
	, _ownedSelector(std::move(descriptor.ownedSelector))
	, _selector(descriptor.nonOwnedSelector
	  ? descriptor.nonOwnedSelector
	  : _ownedSelector.data())
	, _heightRatio(st::emojiPanHeightRatio)
	, _minContentHeight(st::emojiPanMinHeight)
	, _maxContentHeight(st::emojiPanMaxHeight)
	, _shadow(_selector->st().showAnimation.shadow) {
	Expects(_selector != nullptr);

	_selector->setParent(this);
	_selector->setRoundRadius(st::emojiPanRadius);
	_selector->setAfterShownCallback([=](SelectorTab tab) {
	  if (_regularWindow) {
		_regularWindow->enableGifPauseReason(_selector->level());
	  }
	  });
	_selector->setBeforeHidingCallback([=](SelectorTab tab) {
	  if (_regularWindow) {
		_regularWindow->disableGifPauseReason(_selector->level());
	  }
	  });
	_selector->showRequests(
	) | rpl::on_next([=] {
	  showFromSelector();
	  }, lifetime());

	resize(
	  QRect(0, 0, st::emojiPanWidth, st::emojiPanMaxHeight).marginsAdded(
		innerPadding()).size());

	_contentMaxHeight = st::emojiPanMaxHeight;
	_contentHeight = _contentMaxHeight;

	// BearGram: restore the previously resized panel size.
	_manualWidth = BearGram::ClampedPanelWidth(
	  BearGram::Current().panelWidth);
	_manualHeight = BearGram::ClampedPanelHeight(
	  BearGram::Current().panelHeight);
	_manualSize = (_manualWidth > 0) || (_manualHeight > 0);
	if (!_manualWidth) {
	  _manualWidth = st::emojiPanWidth;
	}
	if (!_manualHeight) {
	  _manualHeight = st::emojiPanMaxHeight;
	}
	ensureResizeHandles();

	_selector->resize(st::emojiPanWidth, _contentHeight);
	_selector->move(innerRect().topLeft());

	_hideTimer.setCallback([this] { hideByTimerOrLeave(); });

	_selector->checkForHide(
	) | rpl::on_next([=] {
	  if (!rect().contains(mapFromGlobal(QCursor::pos()))) {
		_hideTimer.callOnce(kDelayedHideTimeoutMs);
	  }
	  }, lifetime());

	_selector->cancelled(
	) | rpl::on_next([=] {
	  hideAnimated();
	  }, lifetime());

	if (_regularWindow) {
	  _regularWindow->session().data().stickers().gifWithCaptionSent(
	  ) | rpl::on_next([=] {
		hideAnimated();
		}, lifetime());
	}

	_selector->slideFinished(
	) | rpl::on_next([=] {
	  InvokeQueued(this, [=] {
		if (_hideAfterSlide) {
		  startOpacityAnimation(true);
		}
		});
	  }, lifetime());

	macWindowDeactivateEvents(
	) | rpl::filter([=] {
	  return !isHidden() && !preventAutoHide();
	  }) | rpl::on_next([=] {
		hideAnimated();
		}, lifetime());

	  setAttribute(Qt::WA_OpaquePaintEvent, false);

	  hideChildren();
	  hide();
  }

  not_null<TabbedSelector*> TabbedPanel::selector() const {
	return _selector;
  }

  void TabbedPanel::moveBottomRight(int bottom, int right) {
	const auto isNew = (_bottom != bottom || _right != right);
	_bottom = bottom;
	_right = right;
	// If the panel is already shown, update the position.
	if (!isHidden() && isNew) {
	  moveHorizontally();
	}
	else {
	  updateContentHeight();
	}
  }

  void TabbedPanel::moveTopRight(int top, int right) {
	const auto isNew = (_top != top || _right != right);
	_top = top;
	_right = right;
	// If the panel is already shown, update the position.
	if (!isHidden() && isNew) {
	  moveHorizontally();
	}
	else {
	  updateContentHeight();
	}
  }

  void TabbedPanel::setDesiredHeightValues(
	float64 ratio,
	int minHeight,
	int maxHeight) {
	_heightRatio = ratio;
	_minContentHeight = minHeight;
	_maxContentHeight = maxHeight;
	if (_manualSize) {
	  applyManualSize();
	}
	else {
	  updateContentHeight();
	}
  }

  // BearGram: corner handles to resize the panel.
  void TabbedPanel::ensureResizeHandles() {
	if (_topHandle) {
	  return;
	}
	const auto kind = _dropDown
	  ? ResizeHandle::Kind::BottomLeftCorner
	  : ResizeHandle::Kind::TopLeftCorner;
	_topHandle = std::make_unique<ResizeHandle>(this, ResizeHandle::Kind::Top);
	_leftHandle = std::make_unique<ResizeHandle>(
	  this,
	  ResizeHandle::Kind::Left);
	_cornerHandle = std::make_unique<ResizeHandle>(this, kind);
	updateResizeHandlesGeometry();
  }

  void TabbedPanel::updateResizeHandlesGeometry() {
	if (!_topHandle) {
	  return;
	}
	const auto inner = innerRect();
	const auto size = kResizeEdgeSize;
	_topHandle->place(
	  inner.width() + 2 * size,
	  size,
	  inner.x() - size,
	  _dropDown ? (inner.y() + inner.height()) : inner.y());
	_leftHandle->place(
	  size,
	  inner.height(),
	  inner.x() - size,
	  inner.y());
	_cornerHandle->place(
	  size,
	  size,
	  inner.x() - size,
	  _dropDown
	  ? (inner.y() + inner.height() - _cornerHandle->height())
	  : inner.y());
  }

  void TabbedPanel::applyManualSize() {
	_manualSize = true;
	_manualWidth = BearGram::ClampedPanelWidth(_manualWidth);
	if (!_manualWidth) {
	  _manualWidth = st::emojiPanWidth;
	}
	_manualHeight = BearGram::ClampedPanelHeight(_manualHeight);
	if (!_manualHeight) {
	  _manualHeight = st::emojiPanMaxHeight;
	}
	updateContentHeight();
  }

  void TabbedPanel::saveManualSize() {
	BearGram::Update([&](BearGram::Settings& settings) {
	  settings.panelWidth = _manualWidth;
	  settings.panelHeight = _manualHeight;
	  });
  }

  [[nodiscard]] int TabbedPanel::manualContentHeight() const {
	auto result = BearGram::ClampedPanelHeight(_manualHeight);
	accumulate_max(result, _minContentHeight);
	accumulate_min(result, _maxContentHeight);
	return result;
  }

  void TabbedPanel::setShowAnimationOrigin(Ui::PanelAnimation::Origin origin) {
	_showAnimationOrigin = origin;
  }

  void TabbedPanel::setDropDown(bool dropDown) {
	selector()->setDropDown(dropDown);
	_dropDown = dropDown;
	if (_cornerHandle) {
	  _cornerHandle->setKind(dropDown
		? ResizeHandle::Kind::BottomLeftCorner
		: ResizeHandle::Kind::TopLeftCorner);
	}
	updateResizeHandlesGeometry();
  }

  void TabbedPanel::updateContentHeight() {
	auto addedHeight = innerPadding().top() + innerPadding().bottom();
	auto marginsHeight = _selector->marginTop() + _selector->marginBottom();
	auto availableHeight = _dropDown
	  ? (parentWidget()->height() - _top - marginsHeight)
	  : (_bottom - marginsHeight);
	// BearGram: with a manually resized panel keep its height and width.
	auto wantedContentHeight = _manualSize
	  ? (manualContentHeight() - marginsHeight)
	  : (int(base::SafeRound(_heightRatio * availableHeight)) - addedHeight);
	auto wantedContentWidth = _manualSize
	  ? _manualWidth
	  : innerRect().width();
	// BearGram: don't let a manually enlarged panel leave the window.
	auto maximalContentHeight = _manualSize
	  ? std::max(
		std::min(_maxContentHeight, availableHeight - addedHeight),
		_minContentHeight)
	  : _maxContentHeight;
	auto contentHeight = marginsHeight + std::clamp(
	  wantedContentHeight,
	  _minContentHeight,
	  maximalContentHeight);
	auto resultTop = _dropDown
	  ? _top
	  : (_bottom - addedHeight - contentHeight);
	const auto widthChanged = (wantedContentWidth != innerRect().width());
	if (contentHeight == _contentHeight && !widthChanged) {
	  move(x(), resultTop);
	  return;
	}

	_contentHeight = contentHeight;

	resize(QRect(
	  0,
	  0,
	  wantedContentWidth,
	  _contentHeight).marginsAdded(innerPadding()).size());
	if (widthChanged) {
	  // The panel is anchored to the right edge, keep it there.
	  const auto right = std::max(
		parentWidget()->width() - std::max(_right, width()),
		0);
	  moveToRight(right, resultTop);
	}
	else {
	  move(x(), resultTop);
	}

	_selector->resize(wantedContentWidth, _contentHeight);
	updateResizeHandlesGeometry();

	update();
  }

  void TabbedPanel::paintEvent(QPaintEvent* e) {
	auto p = QPainter(this);

	// This call can finish _a_show animation and destroy _showAnimation.
	auto opacityAnimating = _a_opacity.animating();

	auto showAnimating = _a_show.animating();
	if (_showAnimation && !showAnimating) {
	  _showAnimation.reset();
	  if (!opacityAnimating) {
		showChildren();
		_selector->afterShown();
	  }
	}

	if (showAnimating) {
	  Assert(_showAnimation != nullptr);
	  if (auto opacity = _a_opacity.value(_hiding ? 0. : 1.)) {
		_showAnimation->paintFrame(p, 0, 0, width(), _a_show.value(1.), opacity);
	  }
	}
	else if (opacityAnimating) {
	  p.setOpacity(_a_opacity.value(_hiding ? 0. : 1.));
	  p.drawPixmap(0, 0, _cache);
	}
	else if (_hiding || isHidden()) {
	  hideFinished();
	}
	else {
	  if (!_cache.isNull()) _cache = QPixmap();
	  _shadow.paint(p, innerRect(), st::emojiPanRadius);
	}
  }

  void TabbedPanel::moveHorizontally() {
	const auto padding = innerPadding();
	const auto width = innerRect().width() + padding.left() + padding.right();
	const auto right = std::max(
	  parentWidget()->width() - std::max(_right, width),
	  0);
	moveToRight(right, y());
	updateContentHeight();
  }

  void TabbedPanel::enterEventHook(QEnterEvent* e) {
	Core::App().registerLeaveSubscription(this);
	showAnimated();
  }

  bool TabbedPanel::preventAutoHide() const {
	return _selector->preventAutoHide();
  }

  void TabbedPanel::leaveEventHook(QEvent* e) {
	Core::App().unregisterLeaveSubscription(this);
	if (preventAutoHide()) {
	  return;
	}
	if (_a_show.animating() || _a_opacity.animating()) {
	  hideAnimated();
	}
	else {
	  _hideTimer.callOnce(kHideTimeoutMs);
	}
	return RpWidget::leaveEventHook(e);
  }

  void TabbedPanel::otherEnter() {
	showAnimated();
  }

  void TabbedPanel::otherLeave() {
	if (preventAutoHide()) {
	  return;
	}

	if (_a_opacity.animating()) {
	  hideByTimerOrLeave();
	}
	else {
	  // In case of animations disabled add some delay before hiding.
	  // Otherwise if emoji suggestions panel is shown in between
	  // (z-order wise) the emoji toggle button and tabbed panel,
	  // we won't be able to move cursor from the button to the panel.
	  _hideTimer.callOnce(anim::Disabled() ? kHideTimeoutMs : 0);
	}
  }

  void TabbedPanel::hideFast() {
	if (isHidden()) return;

	if (_selector && !_selector->isHidden()) {
	  _selector->beforeHiding();
	}
	_hideTimer.cancel();
	_hiding = false;
	_a_opacity.stop();
	hideFinished();
  }

  void TabbedPanel::opacityAnimationCallback() {
	update();
	if (!_a_opacity.animating()) {
	  if (_hiding) {
		_hiding = false;
		hideFinished();
	  }
	  else if (!_a_show.animating()) {
		showChildren();
		_selector->afterShown();
	  }
	}
  }

  void TabbedPanel::hideByTimerOrLeave() {
	if (isHidden() || preventAutoHide()) {
	  return;
	}
	hideAnimated();
  }

  void TabbedPanel::prepareCacheFor(bool hiding) {
	if (_a_opacity.animating()) {
	  _hiding = hiding;
	  return;
	}

	auto showAnimation = base::take(_a_show);
	auto showAnimationData = base::take(_showAnimation);
	_hiding = false;
	showChildren();

	_cache = Ui::GrabWidget(this);

	_a_show = base::take(showAnimation);
	_showAnimation = base::take(showAnimationData);
	_hiding = hiding;
	if (_a_show.animating()) {
	  hideChildren();
	}
  }

  void TabbedPanel::startOpacityAnimation(bool hiding) {
	if (_selector && !_selector->isHidden()) {
	  _selector->beforeHiding();
	}
	prepareCacheFor(hiding);
	hideChildren();
	_a_opacity.start(
	  [=] { opacityAnimationCallback(); },
	  _hiding ? 1. : 0.,
	  _hiding ? 0. : 1.,
	  st::emojiPanDuration);
  }

  void TabbedPanel::startShowAnimation() {
	if (!_a_show.animating()) {
	  auto image = grabForAnimation();

	  const auto origin = _showAnimationOrigin.value_or(_dropDown
		? Ui::PanelAnimation::Origin::TopRight
		: Ui::PanelAnimation::Origin::BottomRight);
	  _showAnimation = std::make_unique<Ui::PanelAnimation>(
		_selector->st().showAnimation,
		origin);
	  auto inner = rect().marginsRemoved(st::emojiPanMargins);
	  _showAnimation->setFinalImage(
		std::move(image),
		QRect(
		  inner.topLeft() * style::DevicePixelRatio(),
		  inner.size() * style::DevicePixelRatio()),
		st::emojiPanRadius);
	  _showAnimation->setCornerMasks(Images::CornersMask(st::emojiPanRadius));
	  _showAnimation->start();
	}
	hideChildren();
	_a_show.start([this] { update(); }, 0., 1., st::emojiPanShowDuration);
  }

  QImage TabbedPanel::grabForAnimation() {
	auto cache = base::take(_cache);
	auto opacityAnimation = base::take(_a_opacity);
	auto showAnimationData = base::take(_showAnimation);
	auto showAnimation = base::take(_a_show);

	showChildren();
	Ui::SendPendingMoveResizeEvents(this);

	auto result = QImage(
	  size() * style::DevicePixelRatio(),
	  QImage::Format_ARGB32_Premultiplied);
	result.setDevicePixelRatio(style::DevicePixelRatio());
	result.fill(Qt::transparent);
	if (_selector) {
	  QPainter p(&result);
	  Ui::RenderWidget(p, _selector, _selector->pos());
	}

	_a_show = base::take(showAnimation);
	_showAnimation = base::take(showAnimationData);
	_a_opacity = base::take(opacityAnimation);
	_cache = base::take(cache);

	return result;
  }

  void TabbedPanel::hideAnimated() {
	if (isHidden() || _hiding) {
	  return;
	}

	_hideTimer.cancel();
	if (_selector->isSliding()) {
	  _hideAfterSlide = true;
	}
	else {
	  startOpacityAnimation(true);
	}

	// There is no reason to worry about the message scheduling box
	// while it moves the user to the separate scheduled section.
	_shouldFinishHide = _selector->hasMenu();
  }

  void TabbedPanel::toggleAnimated() {
	if (isHidden() || _hiding || _hideAfterSlide) {
	  showAnimated();
	}
	else {
	  hideAnimated();
	}
  }

  void TabbedPanel::hideFinished() {
	hide();
	_a_show.stop();
	_showAnimation.reset();
	_cache = QPixmap();
	_hiding = false;
	_shouldFinishHide = false;
	_selector->hideFinished();
  }

  void TabbedPanel::showAnimated() {
	_hideTimer.cancel();
	_hideAfterSlide = false;
	showStarted();
  }

  void TabbedPanel::showStarted() {
	if (_shouldFinishHide) {
	  return;
	}
	if (isHidden()) {
	  _selector->showStarted();
	  moveHorizontally();
	  raise();
	  show();
	  startShowAnimation();
	}
	else if (_hiding) {
	  startOpacityAnimation(false);
	}
  }

  bool TabbedPanel::eventFilter(QObject* obj, QEvent* e) {
	if (TabbedPanelShowOnClick.value()) {
	  return false;
	}
	else if (e->type() == QEvent::Enter) {
	  otherEnter();
	}
	else if (e->type() == QEvent::Leave) {
	  otherLeave();
	}
	return false;
  }

  void TabbedPanel::showFromSelector() {
	if (isHidden()) {
	  moveHorizontally();
	  startShowAnimation();
	  show();
	}
	showChildren();
	showAnimated();
  }

  style::margins TabbedPanel::innerPadding() const {
	return st::emojiPanMargins;
  }

  QRect TabbedPanel::innerRect() const {
	return rect().marginsRemoved(innerPadding());
  }

  bool TabbedPanel::overlaps(const QRect& globalRect) const {
	if (isHidden() || !_cache.isNull()) return false;

	auto testRect = QRect(mapFromGlobal(globalRect.topLeft()), globalRect.size());
	auto inner = rect().marginsRemoved(st::emojiPanMargins);
	const auto radius = st::emojiPanRadius;
	return inner.marginsRemoved(QMargins(radius, 0, radius, 0)).contains(testRect)
	  || inner.marginsRemoved(QMargins(0, radius, 0, radius)).contains(testRect);
  }

  TabbedPanel::~TabbedPanel() {
	hideFast();
	if (!_ownedSelector && _regularWindow) {
	  _regularWindow->takeTabbedSelectorOwnershipFrom(this);
	}
  }

} // namespace ChatHelpers
