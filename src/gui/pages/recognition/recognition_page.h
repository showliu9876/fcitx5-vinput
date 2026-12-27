#pragma once

#include <QCheckBox>
#include <QListWidget>
#include <QPushButton>
#include <QString>
#include <QWidget>

#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"

#include "config.h"

namespace vinput::gui {

#if VINPUT_ENABLE_LOCAL_ASR
class HotwordPage;
#endif

class RecognitionPage : public QWidget {
  Q_OBJECT

public:
  explicit RecognitionPage(QWidget* parent = nullptr);

  void reload();

#if VINPUT_ENABLE_LOCAL_ASR
  [[nodiscard]] bool vadEnabled() const;
  [[nodiscard]] QString hotwordsFilePath() const;
  [[nodiscard]] QString hotwordsContent() const;
  [[nodiscard]] bool hasHotwordsLoadError() const;
#endif

private:
  void reloadVad();
  void populateAsrList(const CoreConfig& config,
                       const vinput::dbus::AsrBackendState* backend_state);
  void applyAsrConfigChange();

#if VINPUT_ENABLE_LOCAL_ASR
  QCheckBox* chkVadEnabled_{nullptr};
  HotwordPage* hotwordPage_{nullptr};
#endif
  QListWidget* listAsrProviders_{nullptr};
  QPushButton* btnAsrEdit_{nullptr};
  QPushButton* btnAsrSetActive_{nullptr};

  void refreshAsrList();
  void updateAsrButtons();
  void onAsrEdit();
  void onAsrSetActive();
};

} // namespace vinput::gui
