#include "pages/control/control_page.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QString>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "common/audio/pulse_device.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/tap_hold.h"
#include "common/utils/sandbox.h"

#include "cli/runtime/dbus_client.h"
#include "cli/runtime/systemd_client.h"

#include "gui/utils/config_manager.h"

#include "utils/gui_helpers.h"
#include "widgets/hotkey_edit.h"

namespace vinput::gui {

QWidget* ControlPage::buildAudioSection() {
  auto* audioFrame = new QFrame();
  audioFrame->setFrameShape(QFrame::StyledPanel);
  auto* audioLayout = new QVBoxLayout(audioFrame);
  audioLayout->addWidget(new QLabel(tr("<b>Audio</b>")));

  auto* formLayout = new QFormLayout();
  formLayout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

  comboDevice_->setEditable(false);
  formLayout->addRow(tr("Capture Device:"), comboDevice_);

  auto* gainRow = new QHBoxLayout();
  spinInputGain_->setRange(0.1, 10.0);
  spinInputGain_->setSingleStep(0.1);
  spinInputGain_->setDecimals(1);
  spinInputGain_->setToolTip(tr("Microphone gain multiplier applied to captured audio."));
  chkNormalizeAudio_ = new QCheckBox(tr("Normalize audio"));
  chkNormalizeAudio_->setToolTip(
      tr("Apply peak normalization to captured audio before recognition."));
  gainRow->addWidget(spinInputGain_);
  gainRow->addSpacing(12);
  gainRow->addWidget(chkNormalizeAudio_);
  gainRow->addStretch();
  formLayout->addRow(tr("Input gain:"), gainRow);

  auto* duckRow = new QHBoxLayout();
  chkDuckOutput_ = new QCheckBox(tr("Reduce output volume while recording"));
  chkDuckOutput_->setToolTip(tr("Lower the system output volume while recording, then restore it. "
                                "Useful when speaker sound leaks into the microphone."));
  spinDuckVolume_->setRange(0, 100);
  spinDuckVolume_->setSuffix(tr(" %"));
  spinDuckVolume_->setToolTip(tr("Fraction of the current output volume to keep while recording."));
  duckRow->addWidget(chkDuckOutput_);
  duckRow->addSpacing(12);
  duckRow->addWidget(spinDuckVolume_);
  duckRow->addStretch();
  formLayout->addRow(QString(), duckRow);

  connect(chkDuckOutput_, &QCheckBox::toggled, spinDuckVolume_, &QWidget::setEnabled);
  spinDuckVolume_->setEnabled(chkDuckOutput_->isChecked());

  audioLayout->addLayout(formLayout);
  return audioFrame;
}

QWidget* ControlPage::buildPreviewSection() {
  using Preview = CoreConfig::Preview;
  using NonStreaming = CoreConfig::Preview::NonStreaming;

  auto* previewFrame = new QFrame();
  previewFrame->setFrameShape(QFrame::StyledPanel);
  auto* previewLayout = new QVBoxLayout(previewFrame);
  previewLayout->addWidget(new QLabel(tr("<b>Live Preview</b>")));

  auto* modeRow = new QHBoxLayout();
  modeRow->addWidget(new QLabel(tr("Preview mode:")));

  auto* modeGroup = new QButtonGroup(previewFrame);
  radioSingleLinePreview_ = new QRadioButton(tr("Single-line"));
  radioSingleLinePreview_->setToolTip(
      tr("Keep live preview on one line in the candidate panel. Long text is abbreviated as "
         "'head...tail'."));
  radioMultilinePreview_ = new QRadioButton(tr("Multiline"));
  radioMultilinePreview_->setToolTip(
      tr("Wrap long live preview text across multiple lines without abbreviating."));
  modeGroup->addButton(radioSingleLinePreview_);
  modeGroup->addButton(radioMultilinePreview_);
  radioSingleLinePreview_->setChecked(true);

  spinPreviewMaxWidth_ = new QSpinBox();
  spinPreviewMaxWidth_->setRange(Preview::kMinMaxWidth, Preview::kMaxMaxWidth);
  spinPreviewMaxWidth_->setSuffix(tr(" cols"));
  spinPreviewMaxWidth_->setToolTip(
      tr("Maximum visual column width before abbreviating (single-line) or wrapping (multiline). "
         "Set to 0 to disable."));
  modeRow->addWidget(radioSingleLinePreview_);
  modeRow->addWidget(radioMultilinePreview_);
  modeRow->addSpacing(12);
  modeRow->addWidget(new QLabel(tr("Display width:")));
  modeRow->addWidget(spinPreviewMaxWidth_);
  modeRow->addStretch();
  previewLayout->addLayout(modeRow);

  auto* nonStreamingRow = new QHBoxLayout();
  chkNonStreamingPreview_ = new QCheckBox(tr("Non-streaming preview"));
  chkNonStreamingPreview_->setToolTip(
      tr("Periodically decode a recent audio window for local offline models while recording."));
  spinPreviewIntervalMs_ = new QSpinBox();
  spinPreviewIntervalMs_->setRange(NonStreaming::kMinIntervalMs, NonStreaming::kMaxIntervalMs);
  spinPreviewIntervalMs_->setSingleStep(100);
  spinPreviewIntervalMs_->setSuffix(QStringLiteral(" ms"));
  spinPreviewWindowSecs_ = new QSpinBox();
  spinPreviewWindowSecs_->setRange(NonStreaming::kMinWindowSecs, NonStreaming::kMaxWindowSecs);
  spinPreviewWindowSecs_->setSuffix(QStringLiteral(" s"));
  nonStreamingRow->addWidget(chkNonStreamingPreview_);
  nonStreamingRow->addSpacing(12);
  nonStreamingRow->addWidget(new QLabel(tr("Interval:")));
  nonStreamingRow->addWidget(spinPreviewIntervalMs_);
  nonStreamingRow->addSpacing(12);
  nonStreamingRow->addWidget(new QLabel(tr("Window:")));
  nonStreamingRow->addWidget(spinPreviewWindowSecs_);
  nonStreamingRow->addStretch();
  previewLayout->addLayout(nonStreamingRow);

  connect(chkNonStreamingPreview_, &QCheckBox::toggled, spinPreviewIntervalMs_,
          &QWidget::setEnabled);
  connect(chkNonStreamingPreview_, &QCheckBox::toggled, spinPreviewWindowSecs_,
          &QWidget::setEnabled);
  spinPreviewIntervalMs_->setEnabled(chkNonStreamingPreview_->isChecked());
  spinPreviewWindowSecs_->setEnabled(chkNonStreamingPreview_->isChecked());

  return previewFrame;
}

QWidget* ControlPage::buildHotkeysSection() {
  auto* hotkeysFrame = new QFrame();
  hotkeysFrame->setFrameShape(QFrame::StyledPanel);
  auto* hotkeysLayout = new QVBoxLayout(hotkeysFrame);
  hotkeysLayout->addWidget(new QLabel(tr("<b>Hotkeys</b>")));

  auto* modeRow = new QHBoxLayout();
  modeRow->addWidget(new QLabel(tr("Trigger mode:")));

  auto* modeGroup = new QButtonGroup(hotkeysFrame);
  radioTriggerTap_ = new QRadioButton(tr("Tap"));
  radioTriggerTap_->setToolTip(tr("Press once to start recording, press again to stop."));
  radioTriggerHold_ = new QRadioButton(tr("Hold"));
  radioTriggerHold_->setToolTip(tr("Hold to record and release to stop."));
  radioTriggerBoth_ = new QRadioButton(tr("Both"));
  radioTriggerBoth_->setToolTip(tr("Tap to toggle recording, or hold and release to stop."));
  modeGroup->addButton(radioTriggerTap_);
  modeGroup->addButton(radioTriggerHold_);
  modeGroup->addButton(radioTriggerBoth_);
  radioTriggerBoth_->setChecked(true);
  modeRow->addWidget(radioTriggerTap_);
  modeRow->addWidget(radioTriggerHold_);
  modeRow->addWidget(radioTriggerBoth_);
  modeRow->addStretch();
  hotkeysLayout->addLayout(modeRow);

  auto* grid = new QGridLayout();
  grid->setColumnStretch(1, 1);
  grid->setColumnStretch(3, 1);

  editTriggerKeys_ = new HotkeyEdit(hotkeysFrame);
  editCommandKeys_ = new HotkeyEdit(hotkeysFrame);
  editMenuKeys_ = new HotkeyEdit(hotkeysFrame);
  editPagePrevKeys_ = new HotkeyEdit(hotkeysFrame);
  editPageNextKeys_ = new HotkeyEdit(hotkeysFrame);

  grid->addWidget(new QLabel(tr("Trigger key:")), 0, 0);
  grid->addWidget(editTriggerKeys_, 0, 1);
  grid->addWidget(new QLabel(tr("Command key:")), 0, 2);
  grid->addWidget(editCommandKeys_, 0, 3);
  grid->addWidget(new QLabel(tr("Palette key:")), 1, 0);
  grid->addWidget(editMenuKeys_, 1, 1);
  grid->addWidget(new QLabel(tr("Previous page:")), 1, 2);
  grid->addWidget(editPagePrevKeys_, 1, 3);
  grid->addWidget(new QLabel(tr("Next page:")), 2, 0);
  grid->addWidget(editPageNextKeys_, 2, 1);
  hotkeysLayout->addLayout(grid);

  return hotkeysFrame;
}

QWidget* ControlPage::buildDaemonSection() {
  auto* daemonFrame = new QFrame();
  daemonFrame->setFrameShape(QFrame::StyledPanel);
  auto* daemonLayout = new QVBoxLayout(daemonFrame);

  auto* statusLayout = new QHBoxLayout();
  statusLayout->addWidget(new QLabel(tr("Daemon Status:")));
  lblDaemonStatus_ = new QLabel(tr("Unknown"));
  QFont boldFont = lblDaemonStatus_->font();
  boldFont.setBold(true);
  lblDaemonStatus_->setFont(boldFont);
  statusLayout->addWidget(lblDaemonStatus_);
  statusLayout->addStretch();
  daemonLayout->addLayout(statusLayout);

  auto* btnLayout = new QHBoxLayout();
  chkDaemonAutoStart_ = new QCheckBox(tr("Start with system"));
  chkDaemonAutoStart_->setToolTip(tr("Automatically start the daemon when logging in."));
  btnDaemonStart_ = new QPushButton(tr("Start"));
  btnDaemonStop_ = new QPushButton(tr("Stop"));
  btnDaemonRestart_ = new QPushButton(tr("Restart"));
  btnLayout->addWidget(chkDaemonAutoStart_);
  btnLayout->addStretch();
  btnLayout->addWidget(btnDaemonStart_);
  btnLayout->addWidget(btnDaemonStop_);
  btnLayout->addWidget(btnDaemonRestart_);
  daemonLayout->addLayout(btnLayout);

  connect(chkDaemonAutoStart_, &QCheckBox::toggled, this, &ControlPage::onDaemonAutoStartToggled);
  connect(btnDaemonStart_, &QPushButton::clicked, this, &ControlPage::onDaemonStart);
  connect(btnDaemonStop_, &QPushButton::clicked, this, &ControlPage::onDaemonStop);
  connect(btnDaemonRestart_, &QPushButton::clicked, this, &ControlPage::onDaemonRestart);

  return daemonFrame;
}

ControlPage::ControlPage(QWidget* parent)
    : QWidget(parent), comboDevice_(new QComboBox()), spinInputGain_(new QDoubleSpinBox()),
      spinDuckVolume_(new QSpinBox()), daemonRefreshTimer_(new QTimer(this)) {
  auto* layout = new QVBoxLayout(this);

  layout->addWidget(buildAudioSection());
  layout->addSpacing(8);
  layout->addWidget(buildPreviewSection());
  layout->addSpacing(8);
  layout->addWidget(buildHotkeysSection());
  layout->addStretch();
  layout->addWidget(buildDaemonSection());

  connect(daemonRefreshTimer_, &QTimer::timeout, this, &ControlPage::refreshDaemonStatus);
  daemonRefreshTimer_->start(2000);

  connect(&ConfigManager::Get(), &ConfigManager::audioChanged, this, &ControlPage::reloadAudio);
  connect(&ConfigManager::Get(), &ConfigManager::previewChanged, this, &ControlPage::reloadPreview);
  connect(&ConfigManager::Get(), &ConfigManager::hotkeysChanged, this, &ControlPage::reloadHotkeys);

  QTimer::singleShot(0, this, &ControlPage::refreshDaemonStatus);
  QTimer::singleShot(0, this, &ControlPage::refreshDaemonAutoStart);
  QTimer::singleShot(0, this, &ControlPage::checkSandboxPermissions);
}

void ControlPage::reload() {
  refreshDaemonAutoStart();
  reloadAudio();
  reloadPreview();
  reloadHotkeys();
}

void ControlPage::reloadAudio() {
  comboDevice_->clear();
  comboDevice_->addItem("default", "default");

  const auto devices = vinput::pulse::EnumerateAudioSources();
  const CoreConfig config = ConfigManager::Get().Load();
  const QString activeDevice = QString::fromStdString(config.global.captureDevice);

  chkNormalizeAudio_->setChecked(config.asr.normalizeAudio);
  spinInputGain_->setValue(config.asr.inputGain);
  chkDuckOutput_->setChecked(config.global.duckOutputWhileRecording);
  spinDuckVolume_->setValue(static_cast<int>(std::lround(config.global.duckOutputVolume * 100.0)));
  spinDuckVolume_->setEnabled(chkDuckOutput_->isChecked());

  for (const auto& dev : devices) {
    const QString name = QString::fromStdString(dev.name);
    const QString desc = QString::fromStdString(dev.description);
    const QString label = desc.isEmpty() ? name : desc;
    comboDevice_->addItem(label, name);
    if (name == activeDevice) {
      comboDevice_->setCurrentIndex(comboDevice_->count() - 1);
    }
  }
  if (comboDevice_->currentIndex() <= 0) {
    comboDevice_->setCurrentIndex(0);
  }
}

void ControlPage::reloadPreview() {
  const CoreConfig config = ConfigManager::Get().Load();
  radioMultilinePreview_->setChecked(config.preview.multiline);
  radioSingleLinePreview_->setChecked(!config.preview.multiline);
  spinPreviewMaxWidth_->setValue(config.preview.maxWidth);
  chkNonStreamingPreview_->setChecked(config.preview.nonStreaming.enabled);
  spinPreviewIntervalMs_->setValue(config.preview.nonStreaming.intervalMs);
  spinPreviewWindowSecs_->setValue(config.preview.nonStreaming.windowSecs);
  spinPreviewIntervalMs_->setEnabled(chkNonStreamingPreview_->isChecked());
  spinPreviewWindowSecs_->setEnabled(chkNonStreamingPreview_->isChecked());
}

void ControlPage::reloadHotkeys() {
  const CoreConfig config = ConfigManager::Get().Load();
  const auto mode = vinput::frontend::ParseTriggerMode(config.hotkeys.triggerMode);
  radioTriggerTap_->setChecked(mode == vinput::frontend::TriggerMode::Tap);
  radioTriggerHold_->setChecked(mode == vinput::frontend::TriggerMode::Hold);
  radioTriggerBoth_->setChecked(mode == vinput::frontend::TriggerMode::Both);
  editTriggerKeys_->setKeys(config.hotkeys.triggerKeys);
  editCommandKeys_->setKeys(config.hotkeys.commandKeys);
  editMenuKeys_->setKeys(config.hotkeys.menuKeys);
  editPagePrevKeys_->setKeys(config.hotkeys.pagePrevKeys);
  editPageNextKeys_->setKeys(config.hotkeys.pageNextKeys);
}

QString ControlPage::currentDevice() const {
  QString val = comboDevice_->currentData().toString();
  if (val.isEmpty()) {
    val = comboDevice_->currentText();
  }
  return val;
}

bool ControlPage::normalizeAudio() const {
  return chkNormalizeAudio_->isChecked();
}

double ControlPage::inputGain() const {
  return spinInputGain_->value();
}

bool ControlPage::duckOutputEnabled() const {
  return chkDuckOutput_->isChecked();
}

double ControlPage::duckOutputVolume() const {
  return spinDuckVolume_->value() / 100.0;
}

bool ControlPage::multilinePreview() const {
  return radioMultilinePreview_ != nullptr && radioMultilinePreview_->isChecked();
}

int ControlPage::previewMaxWidth() const {
  return spinPreviewMaxWidth_ != nullptr ? spinPreviewMaxWidth_->value()
                                         : CoreConfig::Preview::kDefaultMaxWidth;
}

bool ControlPage::nonStreamingPreviewEnabled() const {
  return chkNonStreamingPreview_ != nullptr && chkNonStreamingPreview_->isChecked();
}

int ControlPage::previewIntervalMs() const {
  return spinPreviewIntervalMs_ != nullptr ? spinPreviewIntervalMs_->value()
                                           : CoreConfig::Preview::NonStreaming::kDefaultIntervalMs;
}

int ControlPage::previewWindowSecs() const {
  return spinPreviewWindowSecs_ != nullptr ? spinPreviewWindowSecs_->value()
                                           : CoreConfig::Preview::NonStreaming::kDefaultWindowSecs;
}

std::string ControlPage::triggerMode() const {
  if (radioTriggerTap_ != nullptr && radioTriggerTap_->isChecked()) {
    return std::string(vinput::frontend::TriggerModeToString(vinput::frontend::TriggerMode::Tap));
  }
  if (radioTriggerHold_ != nullptr && radioTriggerHold_->isChecked()) {
    return std::string(vinput::frontend::TriggerModeToString(vinput::frontend::TriggerMode::Hold));
  }
  return std::string(vinput::frontend::TriggerModeToString(vinput::frontend::TriggerMode::Both));
}

bool ControlPage::parseHotkeys(CoreConfig::Hotkeys* out, std::string* bad_token,
                               QString* bad_label) const {
  if (out == nullptr) {
    return false;
  }
  out->triggerMode = triggerMode();

  struct Field {
    QString label;
    HotkeyEdit* edit;
    std::vector<std::string>* target;
  };
  const std::array<Field, 5> fields = {{
      {.label = tr("Trigger key"), .edit = editTriggerKeys_, .target = &out->triggerKeys},
      {.label = tr("Command key"), .edit = editCommandKeys_, .target = &out->commandKeys},
      {.label = tr("Palette key"), .edit = editMenuKeys_, .target = &out->menuKeys},
      {.label = tr("Previous page"), .edit = editPagePrevKeys_, .target = &out->pagePrevKeys},
      {.label = tr("Next page"), .edit = editPageNextKeys_, .target = &out->pageNextKeys},
  }};
  return std::ranges::all_of(fields, [&](const Field& field) {
    if (field.edit == nullptr || field.edit->parseKeys(field.target, bad_token)) {
      return true;
    }
    if (bad_label != nullptr) {
      *bad_label = field.label;
    }
    return false;
  });
}

void ControlPage::refreshDaemonStatus() {
  vinput::cli::DbusClient dbus;
  std::string err;
  if (!dbus.IsDaemonRunning(&err)) {
    lblDaemonStatus_->setText(tr("Stopped"));
    btnDaemonStart_->setEnabled(true);
    btnDaemonStop_->setEnabled(false);
    btnDaemonRestart_->setEnabled(false);
    return;
  }
  std::string status;
  if (!dbus.GetDaemonStatus(&status, &err)) {
    lblDaemonStatus_->setText(tr("Running (Status Error: %1)").arg(QString::fromStdString(err)));
  } else {
    vinput::dbus::AsrBackendState backend_state;
    std::string state_error;
    const bool have_backend_state = dbus.GetAsrBackendState(&backend_state, &state_error);
    if (have_backend_state && backend_state.reload_in_progress) {
      lblDaemonStatus_->setText(
          tr("Running: %1 (loading backend)").arg(QString::fromStdString(status)));
    } else if (have_backend_state && !backend_state.last_error.empty()) {
      lblDaemonStatus_->setText(
          tr("Running: %1 (backend error)").arg(QString::fromStdString(status)));
    } else {
      lblDaemonStatus_->setText(tr("Running: %1").arg(QString::fromStdString(status)));
    }
  }
  btnDaemonStart_->setEnabled(false);
  btnDaemonStop_->setEnabled(true);
  btnDaemonRestart_->setEnabled(true);
}

void ControlPage::executeDaemonAction(bool restart) {
  btnDaemonStart_->setEnabled(false);
  btnDaemonStop_->setEnabled(false);
  btnDaemonRestart_->setEnabled(false);
  const QPointer<ControlPage> self(this);
  RunInThreadPool([self, restart]() {
    const auto result = restart ? vinput::cli::SystemctlRestartWithDiagnostics()
                                : vinput::cli::SystemctlStartWithDiagnostics();
    QMetaObject::invokeMethod(self, [self, result]() {
      if (!self) {
        return;
      }
      if (!result.ok()) {
        QMessageBox::critical(self, ControlPage::tr("Error"),
                              QString::fromStdString(result.failure_message));
      }
      self->refreshDaemonStatus();
    });
  });
}

void ControlPage::onDaemonStart() {
  executeDaemonAction(false);
}

void ControlPage::onDaemonStop() {
  btnDaemonStop_->setEnabled(false);
  btnDaemonStart_->setEnabled(false);
  btnDaemonRestart_->setEnabled(false);
  const QPointer<ControlPage> self(this);
  RunInThreadPool([self]() {
    vinput::cli::SystemctlStop();
    QMetaObject::invokeMethod(self, [self]() {
      if (!self) {
        return;
      }
      self->refreshDaemonStatus();
    });
  });
}

void ControlPage::onDaemonRestart() {
  executeDaemonAction(true);
}

void ControlPage::refreshDaemonAutoStart() {
  const uint64_t seq = ++daemonAutoStartQuerySeq_;
  const QPointer<ControlPage> self(this);
  RunInThreadPool([self, seq]() {
    const auto is_enabled = vinput::cli::SystemctlIsEnabled();
    QMetaObject::invokeMethod(self, [self, seq, is_enabled]() {
      if (!self || self->updatingDaemonAutoStart_ || seq != self->daemonAutoStartQuerySeq_) {
        return;
      }
      if (is_enabled.has_value()) {
        const QSignalBlocker blocker(self->chkDaemonAutoStart_);
        self->chkDaemonAutoStart_->setChecked(*is_enabled);
      }
    });
  });
}

void ControlPage::onDaemonAutoStartToggled(bool checked) {
  if (updatingDaemonAutoStart_) {
    return;
  }
  updatingDaemonAutoStart_ = true;
  ++daemonAutoStartQuerySeq_;
  chkDaemonAutoStart_->setEnabled(false);

  const QPointer<ControlPage> self(this);
  RunInThreadPool([self, checked]() {
    const auto result = checked ? vinput::cli::SystemctlEnable() : vinput::cli::SystemctlDisable();
    QMetaObject::invokeMethod(self, [self, checked, result]() {
      if (!self) {
        return;
      }
      self->chkDaemonAutoStart_->setEnabled(true);
      self->updatingDaemonAutoStart_ = false;
      if (!result.ok()) {
        const QSignalBlocker blocker(self->chkDaemonAutoStart_);
        self->chkDaemonAutoStart_->setChecked(!checked);
        QMessageBox::critical(self, ControlPage::tr("Error"),
                              QString::fromStdString(result.failure_message));
        return;
      }
    });
  });
}

void ControlPage::checkSandboxPermissions() {
  auto missing = vinput::sandbox::MissingSandboxPermissions();
  if (missing.empty()) {
    return;
  }

  const QString commands = QString::fromStdString(vinput::sandbox::FormatOverrideCommands(missing));
  if (commands.isEmpty()) {
    return;
  }

  QMessageBox msg(this);
  msg.setIcon(QMessageBox::Warning);
  msg.setWindowTitle(tr("Additional Install Required"));
  msg.setText(tr("Vinput requires additional Flatpak permissions. "
                 "Run the following commands, then restart Fcitx5:\n\n%1")
                  .arg(commands));
  msg.exec();
}

} // namespace vinput::gui
