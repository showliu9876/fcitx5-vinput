#pragma once

#include <QCheckBox>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>
#include <QWidget>
#include <optional>
#include <string>
#include <unordered_set>

namespace vinput::gui {

class ExtensionsPage : public QWidget {
  Q_OBJECT

public:
  explicit ExtensionsPage(QWidget* parent = nullptr);

  void reload();

signals:
  void configChanged();

private:
  void executeClientAction(bool start);

  struct SelectedClient {
    int row = -1;
    std::string id;
    std::string kind;
    bool auto_start = false;
    bool is_running = false;
  };
  [[nodiscard]] std::optional<SelectedClient> selectedClient() const;

  void populateClientList();
  void refreshClientStatuses();
  void updateClientButtons();

  QTableWidget* tableClients_{nullptr};
  QPushButton* btnClientStart_{nullptr};
  QPushButton* btnClientStop_{nullptr};
  QPushButton* btnClientEdit_{nullptr};
  QCheckBox* chkClientAutoStart_{nullptr};
  QTimer* statusRefreshTimer_{nullptr};
  bool updatingClientSelection_{false};
  std::unordered_set<std::string> pendingClientIds_;

  void onClientStart();
  void onClientStop();
  void onClientEdit();
  void onClientAutoStartToggled(bool checked);
};

} // namespace vinput::gui
