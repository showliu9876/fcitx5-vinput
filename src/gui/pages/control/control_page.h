#pragma once

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLabel>
#include <QPushButton>
#include <QRadioButton>
#include <QSpinBox>
#include <QString>
#include <QTimer>
#include <QWidget>
#include <cstdint>

namespace vinput::gui {

class ControlPage : public QWidget {
  Q_OBJECT

public:
  explicit ControlPage(QWidget* parent = nullptr);

  void reload();

  // Current device value for saving.
  [[nodiscard]] QString currentDevice() const;

  // Current audio-processing values for saving.
  [[nodiscard]] bool normalizeAudio() const;
  [[nodiscard]] double inputGain() const;
  [[nodiscard]] bool duckOutputEnabled() const;
  [[nodiscard]] double duckOutputVolume() const;

  // Current live-preview values for saving.
  [[nodiscard]] bool multilinePreview() const;
  [[nodiscard]] int previewMaxWidth() const;
  [[nodiscard]] bool nonStreamingPreviewEnabled() const;
  [[nodiscard]] int previewIntervalMs() const;
  [[nodiscard]] int previewWindowSecs() const;

private:
  void executeDaemonAction(bool restart);
  void reloadAudio();
  void reloadPreview();
  QWidget* buildAudioSection();
  QWidget* buildPreviewSection();
  QWidget* buildDaemonSection();

  QComboBox* comboDevice_;
  QCheckBox* chkNormalizeAudio_{nullptr};
  QDoubleSpinBox* spinInputGain_;
  QCheckBox* chkDuckOutput_{nullptr};
  QSpinBox* spinDuckVolume_;
  QRadioButton* radioSingleLinePreview_{nullptr};
  QRadioButton* radioMultilinePreview_{nullptr};
  QSpinBox* spinPreviewMaxWidth_{nullptr};
  QCheckBox* chkNonStreamingPreview_{nullptr};
  QSpinBox* spinPreviewIntervalMs_{nullptr};
  QSpinBox* spinPreviewWindowSecs_{nullptr};

  QLabel* lblDaemonStatus_{nullptr};
  QCheckBox* chkDaemonAutoStart_{nullptr};
  QPushButton* btnDaemonStart_{nullptr};
  QPushButton* btnDaemonStop_{nullptr};
  QPushButton* btnDaemonRestart_{nullptr};
  QTimer* daemonRefreshTimer_{nullptr};
  bool updatingDaemonAutoStart_{false};
  uint64_t daemonAutoStartQuerySeq_{0};

  void refreshDaemonStatus();
  void refreshDaemonAutoStart();
  void onDaemonStart();
  void onDaemonStop();
  void onDaemonRestart();
  void onDaemonAutoStartToggled(bool checked);

  void checkSandboxPermissions();
};

} // namespace vinput::gui
