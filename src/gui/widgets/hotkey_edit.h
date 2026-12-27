#pragma once

#include <QLineEdit>
#include <QPushButton>
#include <QString>
#include <QWidget>
#include <cstdint>
#include <string>
#include <vector>

class QEvent;
class QKeyEvent;
class QObject;

namespace vinput::gui {

// Editable hotkey list field (comma-separated canonical XKB specs) paired with
// a one-shot capture button that supports both standalone modifiers and combos.
class HotkeyEdit : public QWidget {
  Q_OBJECT

public:
  explicit HotkeyEdit(QWidget* parent = nullptr);

  void setKeys(const std::vector<std::string>& keys);
  [[nodiscard]] bool parseKeys(std::vector<std::string>* out, std::string* bad_token) const;

protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  void setRecording(bool active);
  bool handleKeyPress(QKeyEvent* event);
  bool handleKeyRelease(QKeyEvent* event);

  QLineEdit* edit_{nullptr};
  QPushButton* recordBtn_{nullptr};
  bool recording_{false};
  bool hasPendingMod_{false};
  std::uint32_t pendingModSym_{0};
  std::uint8_t pendingModMask_{0};
};

} // namespace vinput::gui
