#include "widgets/hotkey_edit.h"

#include <QEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLineEdit>
#include <QObject>
#include <QPushButton>
#include <QSignalBlocker>
#include <QString>
#include <QStringList>
#include <QWidget>
#include <Qt>
#include <cstdint>
#include <string>
#include <vector>

#include "common/frontend/hotkey.h"

namespace vinput::gui {

namespace {

constexpr std::uint32_t kEscapeKeysym = 0xff1bU;

std::uint8_t QtModifiersToHotkeyMask(Qt::KeyboardModifiers mods) noexcept {
  std::uint8_t mask = vinput::frontend::HotkeyModifier::kNone;
  if (mods.testFlag(Qt::ControlModifier)) {
    mask |= vinput::frontend::HotkeyModifier::kControl;
  }
  if (mods.testFlag(Qt::AltModifier)) {
    mask |= vinput::frontend::HotkeyModifier::kAlt;
  }
  if (mods.testFlag(Qt::ShiftModifier)) {
    mask |= vinput::frontend::HotkeyModifier::kShift;
  }
  if (mods.testFlag(Qt::MetaModifier)) {
    mask |= vinput::frontend::HotkeyModifier::kSuper;
  }
  return mask;
}

} // namespace

HotkeyEdit::HotkeyEdit(QWidget* parent)
    : QWidget(parent), edit_(new QLineEdit(this)), recordBtn_(new QPushButton(tr("Record"), this)) {
  auto* layout = new QHBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(6);

  edit_->setPlaceholderText(QStringLiteral("Alt_R, F8"));
  edit_->setToolTip(tr("Comma-separated X11/XKB key names (e.g. Alt_R, F8, Control+space)."));

  recordBtn_->setCheckable(true);
  recordBtn_->setToolTip(
      tr("Click, then press a key, standalone modifier, or combination. Press Escape to cancel."));
  recordBtn_->installEventFilter(this);

  layout->addWidget(edit_, 1);
  layout->addWidget(recordBtn_);

  connect(recordBtn_, &QPushButton::toggled, this, &HotkeyEdit::setRecording);
}

void HotkeyEdit::setKeys(const std::vector<std::string>& keys) {
  QStringList parts;
  parts.reserve(static_cast<int>(keys.size()));
  for (const auto& key : keys) {
    parts.append(QString::fromStdString(key));
  }
  edit_->setText(parts.join(QStringLiteral(", ")));
}

bool HotkeyEdit::parseKeys(std::vector<std::string>* out, std::string* bad_token) const {
  if (out == nullptr) {
    return false;
  }
  out->clear();
  if (bad_token != nullptr) {
    bad_token->clear();
  }

  const QStringList parts = edit_->text().split(QLatin1Char(','), Qt::SkipEmptyParts);
  for (const QString& raw : parts) {
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty()) {
      continue;
    }
    const std::string token = trimmed.toStdString();
    const auto normalized = vinput::frontend::NormalizeHotkeySpec(token);
    if (!normalized.has_value()) {
      if (bad_token != nullptr) {
        *bad_token = token;
      }
      return false;
    }
    out->push_back(*normalized);
  }
  return true;
}

bool HotkeyEdit::eventFilter(QObject* watched, QEvent* event) {
  if (watched != recordBtn_ || !recording_) {
    return QWidget::eventFilter(watched, event);
  }
  switch (event->type()) {
  case QEvent::ShortcutOverride:
    event->accept();
    return true;
  case QEvent::KeyPress:
    if (auto* key_event = dynamic_cast<QKeyEvent*>(event)) {
      return handleKeyPress(key_event);
    }
    return false;
  case QEvent::KeyRelease:
    if (auto* key_event = dynamic_cast<QKeyEvent*>(event)) {
      return handleKeyRelease(key_event);
    }
    return false;
  case QEvent::FocusOut:
    setRecording(false);
    return false;
  default:
    return QWidget::eventFilter(watched, event);
  }
}

void HotkeyEdit::setRecording(bool active) {
  recording_ = active;
  hasPendingMod_ = false;
  pendingModSym_ = 0;
  pendingModMask_ = 0;

  const QSignalBlocker blocker(recordBtn_);
  recordBtn_->setChecked(active);
  recordBtn_->setText(active ? tr("Press a key...") : tr("Record"));
  if (active) {
    recordBtn_->setFocus(Qt::OtherFocusReason);
  }
}

bool HotkeyEdit::handleKeyPress(QKeyEvent* event) {
  if (event->isAutoRepeat()) {
    return true;
  }
  const auto sym = static_cast<std::uint32_t>(event->nativeVirtualKey());
  if (sym == 0) {
    return true;
  }
  const std::uint8_t mods = QtModifiersToHotkeyMask(event->modifiers());
  if (vinput::frontend::IsModifierKeysym(sym)) {
    pendingModSym_ = sym;
    pendingModMask_ = mods;
    hasPendingMod_ = true;
    const std::string name = vinput::frontend::FormatHotkey(sym, pendingModMask_);
    if (!name.empty()) {
      recordBtn_->setText(QString::fromStdString(name) + QStringLiteral("..."));
    }
    return true;
  }
  if (sym == kEscapeKeysym && mods == vinput::frontend::HotkeyModifier::kNone) {
    setRecording(false);
    return true;
  }
  const std::string formatted = vinput::frontend::FormatHotkey(sym, mods);
  if (!formatted.empty()) {
    edit_->setText(QString::fromStdString(formatted));
  }
  setRecording(false);
  return true;
}

bool HotkeyEdit::handleKeyRelease(QKeyEvent* event) {
  if (event->isAutoRepeat()) {
    return true;
  }
  const auto sym = static_cast<std::uint32_t>(event->nativeVirtualKey());
  if (hasPendingMod_ && sym == pendingModSym_) {
    const std::string formatted = vinput::frontend::FormatHotkey(sym, pendingModMask_);
    if (!formatted.empty()) {
      edit_->setText(QString::fromStdString(formatted));
    }
    setRecording(false);
  }
  return true;
}

} // namespace vinput::gui
