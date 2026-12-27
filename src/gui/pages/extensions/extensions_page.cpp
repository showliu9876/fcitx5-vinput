#include "pages/extensions/extensions_page.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QString>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "common/client/client_manager.h"
#include "common/config/core_config_types.h"
#include "common/registry/registry_i18n.h"

#include "cli/runtime/dbus_client.h"

#include "gui/utils/config_manager.h"
#include "gui/utils/i18n_cache.h"

#include "dialogs/client_dialog.h"
#include "utils/gui_helpers.h"

namespace vinput::gui {

namespace {

bool CallClientLifecycleRpc(const std::string& client_id, bool start, std::string* error) {
  vinput::cli::DbusClient dbus;
  return start ? dbus.StartClient(client_id, error) : dbus.StopClient(client_id, error);
}

template <typename Callback>
void RunClientActionAsync(ExtensionsPage* page, const std::string& client_id, bool start,
                          Callback callback) {
  const QPointer<ExtensionsPage> self(page);
  RunInThreadPool([self, client_id, start, callback = std::move(callback)]() mutable {
    std::string err;
    const bool ok = CallClientLifecycleRpc(client_id, start, &err);
    QMetaObject::invokeMethod(self,
                              [self, callback = std::move(callback), ok, err, start]() mutable {
                                if (!self) {
                                  return;
                                }
                                callback(ok, err, start);
                              });
  });
}

QString FormatClientStatus(bool running, int pid) {
  if (!running) {
    return ExtensionsPage::tr("Stopped");
  }
  if (pid > 0) {
    return ExtensionsPage::tr("Running (%1)").arg(pid);
  }
  return ExtensionsPage::tr("Running");
}

void AppendClientRow(QTableWidget* table, const ClientSpec& client, bool is_trigger,
                     const QString& selected_id, const vinput::cli::ClientStatusMap& status_map,
                     const vinput::registry::I18nMap& i18n_map) {
  const int row = table->rowCount();
  table->insertRow(row);

  const QString id = QString::fromStdString(client.id);
  const auto [running, pid] = vinput::cli::ResolveClientRuntimeStatus(status_map, client.id);

  auto* itemType = new QTableWidgetItem(is_trigger ? ExtensionsPage::tr("[Trigger]")
                                                   : ExtensionsPage::tr("[Receiver]"));
  itemType->setData(Qt::UserRole, id);
  itemType->setData(Qt::UserRole + 1, is_trigger ? "trigger" : "receiver");
  itemType->setData(Qt::UserRole + 2, client.autoStart);
  itemType->setData(Qt::UserRole + 3, running);
  itemType->setData(Qt::UserRole + 4, static_cast<int>(pid));

  auto* itemId = new QTableWidgetItem(
      QString::fromStdString(vinput::registry::LookupTitle(i18n_map, client.id)));
  auto* itemStatus = new QTableWidgetItem(FormatClientStatus(running, static_cast<int>(pid)));
  auto* itemAutostart = new QTableWidgetItem(client.autoStart ? ExtensionsPage::tr("Enabled")
                                                              : ExtensionsPage::tr("Disabled"));

  table->setItem(row, 0, itemType);
  table->setItem(row, 1, itemId);
  table->setItem(row, 2, itemStatus);
  table->setItem(row, 3, itemAutostart);

  if (id == selected_id) {
    table->selectRow(row);
  }
}

ClientSpec* FindClientSpec(CoreConfig& config, std::string_view kind, std::string_view id) {
  auto& list = (kind == "trigger") ? config.triggers : config.receivers;
  for (auto& client : list) {
    if (client.id == id) {
      return &client;
    }
  }
  return nullptr;
}

bool UpdateClientAutostart(CoreConfig& config, std::string_view client_id, std::string_view kind,
                           bool checked) {
  ClientSpec* client = FindClientSpec(config, kind, client_id);
  if (client == nullptr) {
    return false;
  }
  client->autoStart = checked;
  return true;
}

} // namespace

ExtensionsPage::ExtensionsPage(QWidget* parent)
    : QWidget(parent), tableClients_(new QTableWidget(this)),
      statusRefreshTimer_(new QTimer(this)) {
  auto* layout = new QVBoxLayout(this);

  auto* clientFrame = new QFrame();
  clientFrame->setFrameShape(QFrame::StyledPanel);
  auto* clientLayout = new QVBoxLayout(clientFrame);
  clientLayout->addWidget(new QLabel(tr("<b>Client Processes</b>")));

  auto* clientContentLayout = new QHBoxLayout();

  tableClients_->setColumnCount(4);
  tableClients_->setHorizontalHeaderLabels({tr("Type"), tr("Name"), tr("Status"), tr("Autostart")});
  tableClients_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
  tableClients_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  tableClients_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
  tableClients_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
  tableClients_->horizontalHeader()->setStretchLastSection(false);
  tableClients_->verticalHeader()->setVisible(false);
  tableClients_->setSelectionBehavior(QAbstractItemView::SelectRows);
  tableClients_->setSelectionMode(QAbstractItemView::SingleSelection);
  tableClients_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  tableClients_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
  tableClients_->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
  tableClients_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
  tableClients_->setMinimumHeight(100);

  clientContentLayout->addWidget(tableClients_);

  auto* clientBtnLayout = new QVBoxLayout();
  btnClientStart_ = new QPushButton(tr("Start"));
  btnClientStop_ = new QPushButton(tr("Stop"));
  btnClientEdit_ = new QPushButton(tr("Edit"));
  chkClientAutoStart_ = new QCheckBox(tr("Start with daemon"));
  chkClientAutoStart_->setToolTip(tr("Automatically start this client when the daemon starts."));

  btnClientStart_->setEnabled(false);
  btnClientStop_->setEnabled(false);
  btnClientEdit_->setEnabled(false);
  chkClientAutoStart_->setEnabled(false);

  clientBtnLayout->addWidget(btnClientStart_);
  clientBtnLayout->addWidget(btnClientStop_);
  clientBtnLayout->addWidget(btnClientEdit_);
  clientBtnLayout->addWidget(chkClientAutoStart_);
  clientBtnLayout->addStretch();
  clientContentLayout->addLayout(clientBtnLayout);
  clientLayout->addLayout(clientContentLayout);
  layout->addWidget(clientFrame);

  connect(btnClientStart_, &QPushButton::clicked, this, &ExtensionsPage::onClientStart);
  connect(btnClientStop_, &QPushButton::clicked, this, &ExtensionsPage::onClientStop);
  connect(btnClientEdit_, &QPushButton::clicked, this, &ExtensionsPage::onClientEdit);
  connect(chkClientAutoStart_, &QCheckBox::toggled, this,
          &ExtensionsPage::onClientAutoStartToggled);
  connect(tableClients_, &QTableWidget::itemSelectionChanged, this,
          &ExtensionsPage::updateClientButtons);
  connect(&I18nCache::Get(), &I18nCache::mapUpdated, this, &ExtensionsPage::populateClientList);
  connect(&ConfigManager::Get(), &ConfigManager::clientsChanged, this,
          &ExtensionsPage::populateClientList);

  connect(statusRefreshTimer_, &QTimer::timeout, this, &ExtensionsPage::refreshClientStatuses);
  statusRefreshTimer_->start(2000);
}

void ExtensionsPage::reload() {
  populateClientList();
}

void ExtensionsPage::populateClientList() {
  const auto i18n_map = I18nCache::Get().GetMap();
  const QString selected_id =
      (tableClients_->currentRow() >= 0 &&
       tableClients_->item(tableClients_->currentRow(), 0) != nullptr)
          ? tableClients_->item(tableClients_->currentRow(), 0)->data(Qt::UserRole).toString()
          : QString{};

  tableClients_->setRowCount(0);
  const CoreConfig config = ConfigManager::Get().Load();
  vinput::cli::DbusClient dbus;
  const auto status_map = dbus.GetClientStatusesMap();

  for (const auto& trigger : config.triggers) {
    AppendClientRow(tableClients_, trigger, true, selected_id, status_map, i18n_map);
  }
  for (const auto& receiver : config.receivers) {
    AppendClientRow(tableClients_, receiver, false, selected_id, status_map, i18n_map);
  }

  updateClientButtons();
}

void ExtensionsPage::refreshClientStatuses() {
  vinput::cli::DbusClient dbus;
  const auto status_map = dbus.GetClientStatusesMap();
  const int count = tableClients_->rowCount();
  for (int row = 0; row < count; ++row) {
    auto* itemType = tableClients_->item(row, 0);
    auto* itemStatus = tableClients_->item(row, 2);
    if (itemType == nullptr || itemStatus == nullptr) {
      continue;
    }
    const std::string id = itemType->data(Qt::UserRole).toString().toStdString();
    const auto [running, pid] = vinput::cli::ResolveClientRuntimeStatus(status_map, id);

    itemType->setData(Qt::UserRole + 3, running);
    itemType->setData(Qt::UserRole + 4, static_cast<int>(pid));
    itemStatus->setText(FormatClientStatus(running, static_cast<int>(pid)));
  }
  updateClientButtons();
}

std::optional<ExtensionsPage::SelectedClient> ExtensionsPage::selectedClient() const {
  if (tableClients_->selectionModel() == nullptr ||
      tableClients_->selectionModel()->selectedRows().isEmpty()) {
    return std::nullopt;
  }
  const int row = tableClients_->currentRow();
  if (row < 0) {
    return std::nullopt;
  }
  auto* item = tableClients_->item(row, 0);
  if (item == nullptr) {
    return std::nullopt;
  }
  return SelectedClient{
      .row = row,
      .id = item->data(Qt::UserRole).toString().toStdString(),
      .kind = item->data(Qt::UserRole + 1).toString().toStdString(),
      .auto_start = item->data(Qt::UserRole + 2).toBool(),
      .is_running = item->data(Qt::UserRole + 3).toBool(),
  };
}

void ExtensionsPage::updateClientButtons() {
  const auto client = selectedClient();
  if (!client.has_value()) {
    btnClientStart_->setEnabled(false);
    btnClientStop_->setEnabled(false);
    btnClientEdit_->setEnabled(false);
    chkClientAutoStart_->setEnabled(false);
    updatingClientSelection_ = true;
    chkClientAutoStart_->setChecked(false);
    updatingClientSelection_ = false;
    return;
  }
  const bool is_pending = pendingClientIds_.contains(client->id);
  btnClientStart_->setEnabled(!is_pending && !client->is_running);
  btnClientStop_->setEnabled(!is_pending && client->is_running);
  btnClientEdit_->setEnabled(!is_pending);
  chkClientAutoStart_->setEnabled(true);
  updatingClientSelection_ = true;
  chkClientAutoStart_->setChecked(client->auto_start);
  updatingClientSelection_ = false;
}

void ExtensionsPage::executeClientAction(bool start) {
  const auto client = selectedClient();
  if (!client.has_value() || pendingClientIds_.contains(client->id)) {
    return;
  }
  pendingClientIds_.insert(client->id);
  btnClientStart_->setEnabled(false);
  btnClientStop_->setEnabled(false);

  RunClientActionAsync(
      this, client->id, start,
      [this, client_id = client->id](bool ok, const std::string& err, bool is_start) {
        pendingClientIds_.erase(client_id);
        if (!ok) {
          const QString msg =
              is_start ? tr("Failed to start client: %1") : tr("Failed to stop client: %1");
          QMessageBox::warning(this, tr("Warning"), msg.arg(QString::fromStdString(err)));
        }
        refreshClientStatuses();
      });
}

void ExtensionsPage::onClientStart() {
  executeClientAction(true);
}

void ExtensionsPage::onClientStop() {
  executeClientAction(false);
}

void ExtensionsPage::onClientEdit() {
  const auto client = selectedClient();
  if (!client.has_value()) {
    return;
  }

  CoreConfig config;
  std::string load_error;
  if (!ConfigManager::Get().TryLoad(&config, &load_error)) {
    QMessageBox::critical(
        this, tr("Error"),
        tr("Failed to load configuration: %1").arg(QString::fromStdString(load_error)));
    return;
  }

  const ClientSpec* spec = FindClientSpec(config, client->kind, client->id);
  if (spec == nullptr) {
    QMessageBox::warning(this, tr("Warning"), tr("Client not found."));
    populateClientList();
    return;
  }

  const bool is_trigger = client->kind == "trigger";
  ClientSpec updated;
  if (!ShowClientDialog(this, is_trigger ? tr("Edit Trigger") : tr("Edit Receiver"), *spec,
                        &updated)) {
    return;
  }

  // Re-read before applying so concurrent edits from other processes are preserved.
  CoreConfig fresh_config;
  if (!ConfigManager::Get().TryLoad(&fresh_config, &load_error)) {
    QMessageBox::critical(
        this, tr("Error"),
        tr("Configuration is corrupted or unreadable: %1").arg(QString::fromStdString(load_error)));
    return;
  }
  ClientSpec* target = FindClientSpec(fresh_config, client->kind, client->id);
  if (target == nullptr) {
    QMessageBox::warning(this, tr("Warning"), tr("Client not found."));
    populateClientList();
    return;
  }

  *target = std::move(updated);
  if (!ConfigManager::Get().Save(fresh_config)) {
    QMessageBox::critical(this, tr("Error"), tr("Failed to save config."));
    return;
  }
}

void ExtensionsPage::onClientAutoStartToggled(bool checked) {
  if (updatingClientSelection_) {
    return;
  }
  const auto client = selectedClient();
  if (!client.has_value()) {
    return;
  }

  CoreConfig config = ConfigManager::Get().Load();
  if (!UpdateClientAutostart(config, client->id, client->kind, checked)) {
    return;
  }

  if (!ConfigManager::Get().Save(config)) {
    updatingClientSelection_ = true;
    chkClientAutoStart_->setChecked(client->auto_start);
    updatingClientSelection_ = false;
    QMessageBox::critical(this, tr("Error"), tr("Failed to save config."));
    return;
  }

  if (auto* item = tableClients_->item(client->row, 0)) {
    item->setData(Qt::UserRole + 2, checked);
  }
  if (auto* autostartItem = tableClients_->item(client->row, 3)) {
    autostartItem->setText(checked ? tr("Enabled") : tr("Disabled"));
  }
}

} // namespace vinput::gui
