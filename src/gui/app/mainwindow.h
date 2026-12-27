#pragma once

#include <QMainWindow>
#include <QString>
#include <QTabWidget>
#include <QWidget>
#include <cstdint>
#include <optional>

#include "config.h"

struct CoreConfig;
class QPushButton;

namespace vinput::gui {
class ControlPage;
class RecognitionPage;
class LlmPage;
class ExtensionsPage;
class ResourcePage;
} // namespace vinput::gui

class MainWindow : public QMainWindow {
  Q_OBJECT

public:
  enum class UpdateCheckResult : std::uint8_t {
    NetworkError,
    ParseError,
    UpToDate,
    UpdateAvailable,
  };

  struct UpdatePayload {
    QString id;
    QString version;
    QString title;
    QString text;
    QString url;
  };

  explicit MainWindow(QWidget* parent = nullptr);
  ~MainWindow() override;

  MainWindow(const MainWindow&) = delete;
  MainWindow& operator=(const MainWindow&) = delete;
  MainWindow(MainWindow&&) = delete;
  MainWindow& operator=(MainWindow&&) = delete;

private:
  void onSaveClicked();
  bool saveHotkeys(CoreConfig* config);
#if VINPUT_ENABLE_LOCAL_ASR
  bool saveHotwords(CoreConfig* config);
#endif
  static void onOpenConfigClicked();
  void onCheckUpdateClicked();
  void resetCheckUpdateButton();
  void dispatchNotificationResult(bool manual, const std::optional<UpdatePayload>& payload,
                                  bool fetch_ok);
  void onManualCheckCompleted(UpdateCheckResult result,
                              const std::optional<UpdatePayload>& payload = std::nullopt);
  void onNotificationReady(const QString& id, const QString& title, const QString& text,
                           const QString& url);

  void checkNotification(bool manual = false);

  QTabWidget* tabWidget_;
  QPushButton* btnCheckUpdate_{nullptr};
  bool checking_update_{false};

  vinput::gui::ControlPage* controlPage_;
  vinput::gui::RecognitionPage* recognitionPage_;
  vinput::gui::LlmPage* llmPage_;
  vinput::gui::ExtensionsPage* extensionsPage_;
  vinput::gui::ResourcePage* resourcePage_;
};
