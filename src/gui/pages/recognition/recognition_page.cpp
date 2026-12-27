#include "pages/recognition/recognition_page.h"

#include <QCheckBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QString>
#include <QStringList>
#include <QVBoxLayout>
#include <QWidget>
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/registry/registry_i18n.h"

#include "cli/runtime/dbus_client.h"

#include "gui/utils/config_manager.h"
#include "gui/utils/i18n_cache.h"

#include "config.h"
#include "dialogs/asr_provider_dialog.h"
#if VINPUT_ENABLE_LOCAL_ASR
#include "pages/hotwords/hotword_page.h"
#endif
#include "utils/gui_helpers.h"

namespace vinput::gui {

namespace {

bool GetAsrBackendState(vinput::dbus::AsrBackendState* state, std::string* error = nullptr) {
  vinput::cli::DbusClient dbus;
  std::string daemon_error;
  if (!dbus.IsDaemonRunning(&daemon_error)) {
    if (error != nullptr) {
      *error = daemon_error;
    }
    return false;
  }
  return dbus.GetAsrBackendState(state, error);
}

template <typename Callback>
void RunGetAsrBackendStateAsync(RecognitionPage* page, Callback callback) {
  const QPointer<RecognitionPage> self(page);
  RunInThreadPool([self, callback = std::move(callback)]() mutable {
    vinput::dbus::AsrBackendState state;
    std::string err;
    const bool ok = GetAsrBackendState(&state, &err);
    QMetaObject::invokeMethod(self,
                              [self, callback = std::move(callback), ok, state, err]() mutable {
                                if (!self) {
                                  return;
                                }
                                callback(ok, state, err);
                              });
  });
}

struct AsrDisplayContext {
  QString selected_id;
  QString effective_id;
  QString target_id;
  bool reload_in_progress = false;
  bool reload_failed = false;
  const vinput::dbus::AsrBackendState* backend_state = nullptr;
  vinput::registry::I18nMap i18n_map;
};

QString FormatProviderDetail(const AsrProvider& provider,
                             const vinput::registry::I18nMap& i18n_map) {
  if (const auto* local = std::get_if<LocalAsrProvider>(&provider)) {
    if (local->model.empty()) {
      return RecognitionPage::tr("(not set)");
    }
    const auto title = vinput::registry::LookupTitle(i18n_map, local->model);
    return QString::fromStdString(title);
  }
  if (const auto* command = std::get_if<CommandAsrProvider>(&provider)) {
    return QString::fromStdString(command->command);
  }
  return {};
}

QStringList BuildProviderMarkers(const QString& id, const AsrDisplayContext& ctx) {
  QStringList markers;
  if (id == ctx.selected_id) {
    markers << RecognitionPage::tr("configured");
  }
  if (id == ctx.effective_id) {
    markers << RecognitionPage::tr("effective");
  }
  if (ctx.reload_in_progress && id == ctx.target_id && id != ctx.effective_id) {
    markers << RecognitionPage::tr("loading");
  }
  if (ctx.reload_failed && id == ctx.target_id) {
    markers << RecognitionPage::tr("reload failed");
  }
  return markers;
}

QString FormatRemoteEndpoints(const vinput::dbus::AsrBackendState* backend_state) {
  if (backend_state == nullptr || backend_state->remote_endpoints.empty()) {
    return {};
  }
  QStringList urls;
  urls.reserve(static_cast<decltype(urls.size())>(backend_state->remote_endpoints.size()));
  for (const auto& endpoint : backend_state->remote_endpoints) {
    urls << QString::fromStdString(endpoint);
  }
  return urls.join(" / ");
}

struct AsrProviderLabels {
  QString id;
  QString type;
  QString title;
};

AsrProviderLabels ResolveAsrProviderLabels(const AsrProvider& provider,
                                           const vinput::registry::I18nMap& i18n_map) {
  AsrProviderLabels labels;
  labels.id = QString::fromStdString(AsrProviderId(provider));
  labels.type = QString::fromStdString(std::string(AsrProviderType(provider)));
  const std::string id_str = labels.id.toStdString();
  labels.title = QString::fromStdString(vinput::registry::LookupTitle(i18n_map, id_str));
  return labels;
}

QString BuildProviderDisplay(const AsrProvider& provider, const AsrProviderLabels& labels,
                             const AsrDisplayContext& ctx) {
  QString display = labels.title + " [" + labels.type + "]";
  const QString detail = FormatProviderDetail(provider, ctx.i18n_map);
  if (!detail.isEmpty()) {
    display += " · " + detail;
  }

  const auto markers = BuildProviderMarkers(labels.id, ctx);
  if (!markers.isEmpty()) {
    display += " · " + markers.join(", ");
  }

  if (labels.id == ctx.effective_id) {
    const QString endpoints = FormatRemoteEndpoints(ctx.backend_state);
    if (!endpoints.isEmpty()) {
      display += " · " + endpoints;
    }
  }
  return display;
}

std::optional<AsrProviderData> FindAsrProviderData(const CoreConfig& config,
                                                   std::string_view provider_id) {
  for (const auto& provider : config.asr.providers) {
    if (AsrProviderId(provider) == provider_id) {
      AsrProviderData data;
      data.id = AsrProviderId(provider);
      data.type = std::string(AsrProviderType(provider));
      data.timeout_ms = AsrProviderTimeoutMs(provider);
      if (const auto* local = std::get_if<LocalAsrProvider>(&provider)) {
        data.model = local->model;
      } else if (const auto* cmd = std::get_if<CommandAsrProvider>(&provider)) {
        data.command = cmd->command;
        data.args = cmd->args;
        data.env = cmd->env;
      }
      return data;
    }
  }
  return std::nullopt;
}

bool SameAsrProviderData(const AsrProviderData& lhs, const AsrProviderData& rhs) {
  return lhs.id == rhs.id && lhs.type == rhs.type && lhs.model == rhs.model &&
         lhs.command == rhs.command && lhs.args == rhs.args && lhs.env == rhs.env &&
         lhs.timeout_ms == rhs.timeout_ms;
}

bool ValidateEditState(QWidget* parent, const CoreConfig& fresh_config,
                       const AsrProviderData& current, std::string_view new_id) {
  const QString provider_title =
      QString::fromStdString(vinput::registry::LookupTitle(I18nCache::Get().GetMap(), current.id));
  const auto fresh_data = FindAsrProviderData(fresh_config, current.id);
  if (!fresh_data.has_value()) {
    QMessageBox::warning(
        parent, RecognitionPage::tr("Conflict"),
        RecognitionPage::tr("The provider '%1' was removed or modified by another process.")
            .arg(provider_title));
    return false;
  }
  if (!SameAsrProviderData(*fresh_data, current)) {
    QMessageBox::warning(parent, RecognitionPage::tr("Conflict"),
                         RecognitionPage::tr("The provider '%1' was modified by another process.")
                             .arg(provider_title));
    return false;
  }
  if (new_id != current.id) {
    const bool duplicate = std::ranges::any_of(
        fresh_config.asr.providers, [&](const auto& p) { return AsrProviderId(p) == new_id; });
    if (duplicate) {
      QMessageBox::warning(parent, RecognitionPage::tr("Conflict"),
                           RecognitionPage::tr("A provider with the ID '%1' already exists.")
                               .arg(QString::fromStdString(std::string(new_id))));
      return false;
    }
  }
  return true;
}

AsrProvider MakeAsrProvider(const AsrProviderData& data, std::string_view fallback_id,
                            const AsrProvider* existing = nullptr) {
  const std::string new_id = data.id.empty() ? std::string(fallback_id) : data.id;
#if VINPUT_ENABLE_LOCAL_ASR
  if (data.type == "local") {
    LocalAsrProvider p;
    if (existing != nullptr) {
      if (const auto* prev = std::get_if<LocalAsrProvider>(existing)) {
        p = *prev;
      }
    }
    p.id = new_id;
    p.model = data.model;
    p.timeoutMs = data.timeout_ms;
    return p;
  }
#else
  (void)existing;
#endif
  CommandAsrProvider p;
  p.id = new_id;
  p.command = data.command;
  p.args = data.args;
  p.env = data.env;
  p.timeoutMs = data.timeout_ms;
  return p;
}

} // namespace

RecognitionPage::RecognitionPage(QWidget* parent)
    : QWidget(parent), listAsrProviders_(new QListWidget()) {
  auto* layout = new QVBoxLayout(this);

  // ASR Providers section
  auto* asrFrame = new QFrame();
  asrFrame->setFrameShape(QFrame::StyledPanel);
  auto* asrLayout = new QVBoxLayout(asrFrame);

  asrLayout->addWidget(new QLabel(tr("<b>ASR Providers</b>")));

  auto* asrListLayout = new QHBoxLayout();
  asrListLayout->addWidget(listAsrProviders_);

  auto* asrBtnLayout = new QVBoxLayout();
  btnAsrEdit_ = new QPushButton(tr("Edit"));
  btnAsrSetActive_ = new QPushButton(tr("Activate"));
  asrBtnLayout->addWidget(btnAsrEdit_);
  asrBtnLayout->addWidget(btnAsrSetActive_);
  asrBtnLayout->addStretch();
  asrListLayout->addLayout(asrBtnLayout);
  asrLayout->addLayout(asrListLayout);

#if VINPUT_ENABLE_LOCAL_ASR
  chkVadEnabled_ = new QCheckBox(tr("Trim silence (VAD)"));
  chkVadEnabled_->setToolTip(tr("Use voice activity detection to trim leading/trailing silence."));
  asrLayout->addWidget(chkVadEnabled_);
#endif

  layout->addWidget(asrFrame);

  connect(btnAsrEdit_, &QPushButton::clicked, this, &RecognitionPage::onAsrEdit);
  connect(btnAsrSetActive_, &QPushButton::clicked, this, &RecognitionPage::onAsrSetActive);
  connect(listAsrProviders_, &QListWidget::itemSelectionChanged, this,
          &RecognitionPage::updateAsrButtons);
  btnAsrEdit_->setEnabled(false);
  btnAsrSetActive_->setEnabled(false);

  connect(&I18nCache::Get(), &I18nCache::mapUpdated, this, &RecognitionPage::refreshAsrList);
  connect(&ConfigManager::Get(), &ConfigManager::asrChanged, this,
          &RecognitionPage::refreshAsrList);
#if VINPUT_ENABLE_LOCAL_ASR
  connect(&ConfigManager::Get(), &ConfigManager::vadChanged, this, &RecognitionPage::reloadVad);
#endif

#if VINPUT_ENABLE_LOCAL_ASR
  layout->addSpacing(12);
  auto* hotwordFrame = new QFrame();
  hotwordFrame->setFrameShape(QFrame::StyledPanel);
  auto* hotwordLayout = new QVBoxLayout(hotwordFrame);
  hotwordLayout->addWidget(new QLabel(tr("<b>Hotwords</b>")));
  hotwordPage_ = new HotwordPage(hotwordFrame);
  hotwordLayout->addWidget(hotwordPage_);
  layout->addWidget(hotwordFrame, 1);
#else
  layout->addStretch();
#endif
}

void RecognitionPage::reload() {
  reloadVad();
#if VINPUT_ENABLE_LOCAL_ASR
  if (hotwordPage_ != nullptr) {
    hotwordPage_->reload();
  }
#endif
  refreshAsrList();
}

void RecognitionPage::reloadVad() {
#if VINPUT_ENABLE_LOCAL_ASR
  if (chkVadEnabled_ != nullptr) {
    chkVadEnabled_->setChecked(ConfigManager::Get().Load().asr.vad.enabled);
  }
#endif
}

#if VINPUT_ENABLE_LOCAL_ASR
bool RecognitionPage::vadEnabled() const {
  return chkVadEnabled_ != nullptr && chkVadEnabled_->isChecked();
}

QString RecognitionPage::hotwordsFilePath() const {
  return hotwordPage_ != nullptr ? hotwordPage_->hotwordsFilePath() : QString{};
}

QString RecognitionPage::hotwordsContent() const {
  return hotwordPage_ != nullptr ? hotwordPage_->hotwordsContent() : QString{};
}

bool RecognitionPage::hasHotwordsLoadError() const {
  return hotwordPage_ != nullptr && hotwordPage_->hasLoadError();
}
#endif

void RecognitionPage::refreshAsrList() {
  const CoreConfig config = ConfigManager::Get().Load();
  populateAsrList(config, nullptr);
  RunGetAsrBackendStateAsync(
      this, [this](bool ok, const vinput::dbus::AsrBackendState& state, const std::string&) {
        if (!ok) {
          return;
        }
        populateAsrList(ConfigManager::Get().Load(), &state);
      });
}

void RecognitionPage::populateAsrList(const CoreConfig& config,
                                      const vinput::dbus::AsrBackendState* backend_state) {
  const AsrDisplayContext ctx{
      .selected_id = QString::fromStdString(config.asr.activeProvider),
      .effective_id = (backend_state != nullptr)
                          ? QString::fromStdString(backend_state->effective_provider_id)
                          : QString{},
      .target_id = (backend_state != nullptr)
                       ? QString::fromStdString(backend_state->target_provider_id)
                       : QString{},
      .reload_in_progress = (backend_state != nullptr) && backend_state->reload_in_progress,
      .reload_failed = (backend_state != nullptr) && !backend_state->last_error.empty(),
      .backend_state = backend_state,
      .i18n_map = I18nCache::Get().GetMap(),
  };

  const QString current_selection =
      (listAsrProviders_->currentItem() != nullptr)
          ? listAsrProviders_->currentItem()->data(Qt::UserRole).toString()
          : QString{};

  listAsrProviders_->clear();

  for (const auto& provider : config.asr.providers) {
#if !VINPUT_ENABLE_LOCAL_ASR
    if (std::holds_alternative<LocalAsrProvider>(provider)) {
      continue;
    }
#endif
    const AsrProviderLabels labels = ResolveAsrProviderLabels(provider, ctx.i18n_map);
    const QString display = BuildProviderDisplay(provider, labels, ctx);

    auto* item = new QListWidgetItem(display, listAsrProviders_);
    item->setData(Qt::UserRole, labels.id);
    item->setData(Qt::UserRole + 1, labels.type);
    item->setData(Qt::UserRole + 2, labels.title);
    if (labels.id == current_selection) {
      listAsrProviders_->setCurrentItem(item);
    }
  }
}

void RecognitionPage::updateAsrButtons() {
  auto* item = listAsrProviders_->currentItem();
  if (item == nullptr) {
    btnAsrEdit_->setEnabled(false);
    btnAsrSetActive_->setEnabled(false);
    return;
  }
  const bool is_local = item->data(Qt::UserRole + 1).toString() == "local";
  btnAsrEdit_->setEnabled(!is_local);
  btnAsrSetActive_->setEnabled(true);
}

void RecognitionPage::applyAsrConfigChange() {
  RunReloadAsrBackendAsync(this, [this](bool ok, const std::string& err) {
    if (!ok) {
      QMessageBox::warning(this, tr("Warning"),
                           tr("Config saved, but failed to reload ASR backend: %1")
                               .arg(QString::fromStdString(err)));
    }
    refreshAsrList();
  });
}

void RecognitionPage::onAsrEdit() {
  auto* item = listAsrProviders_->currentItem();
  if (item == nullptr) {
    return;
  }
  const QString provider_id = item->data(Qt::UserRole).toString();

  CoreConfig config;
  std::string load_error;
  if (!ConfigManager::Get().TryLoad(&config, &load_error)) {
    QMessageBox::critical(
        this, tr("Error"),
        tr("Failed to load configuration: %1").arg(QString::fromStdString(load_error)));
    return;
  }

  const auto current_opt = FindAsrProviderData(config, provider_id.toStdString());
  if (!current_opt.has_value()) {
    QMessageBox::warning(this, tr("Warning"), tr("Provider not found."));
    refreshAsrList();
    return;
  }

  auto current = *current_opt;
  AsrProviderData updated;
  if (!ShowAsrProviderDialog(this, tr("Edit ASR Provider"), &current, &updated)) {
    return;
  }

  CoreConfig fresh_config;
  if (!ConfigManager::Get().TryLoad(&fresh_config, &load_error)) {
    QMessageBox::critical(
        this, tr("Error"),
        tr("Configuration is corrupted or unreadable: %1").arg(QString::fromStdString(load_error)));
    return;
  }

  const std::string new_id = updated.id.empty() ? current.id : updated.id;
  if (!ValidateEditState(this, fresh_config, current, new_id)) {
    refreshAsrList();
    return;
  }

  auto target_it = std::ranges::find_if(
      fresh_config.asr.providers, [&](const auto& p) { return AsrProviderId(p) == current.id; });
  if (target_it == fresh_config.asr.providers.end()) {
    refreshAsrList();
    return;
  }

  *target_it = MakeAsrProvider(updated, new_id, &(*target_it));

  if (fresh_config.asr.activeProvider == current.id && new_id != current.id) {
    fresh_config.asr.activeProvider = new_id;
  }

  if (!ConfigManager::Get().Save(fresh_config)) {
    QMessageBox::critical(this, tr("Error"), tr("Failed to save config."));
    return;
  }
  applyAsrConfigChange();
}

void RecognitionPage::onAsrSetActive() {
  auto* item = listAsrProviders_->currentItem();
  if (item == nullptr) {
    return;
  }

  const QString provider_id = item->data(Qt::UserRole).toString();

  CoreConfig config = ConfigManager::Get().Load();
  config.asr.activeProvider = provider_id.toStdString();
  if (!ConfigManager::Get().Save(config)) {
    QMessageBox::critical(this, tr("Error"), tr("Failed to save config."));
    return;
  }
  applyAsrConfigChange();
}

} // namespace vinput::gui
