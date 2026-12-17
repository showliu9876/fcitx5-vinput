#include "common/frontend/palette_session.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <fmt/printf.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "config.h"
#if VINPUT_ASR_HAVE_LOCAL_BACKEND
#include "common/asr/model_manager.h"
#include "common/frontend/palette_core.h"
#endif
#include "common/client/client_manager.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/dbus/dbus_interface.h"
#include "common/i18n.h"
#include "common/llm/provider_model_cache.h"
#include "common/registry/registry_i18n.h"
#include "common/scene/postprocess_scene.h"

namespace vinput::frontend {

namespace {

struct CommandMeta {
  const char* name;
  const char* alias;
  PaletteKind target;
  const char* title_msgid;
  const char* desc_msgid;
};

constexpr CommandMeta kCommands[] = {
    {.name = "model",
     .alias = "m",
     .target = PaletteKind::CommandModel,
     .title_msgid = N_("Cmd-Model"),
     .desc_msgid = N_("Switch command model")},
    {.name = "asr",
     .alias = "a",
     .target = PaletteKind::Asr,
     .title_msgid = N_("ASR"),
     .desc_msgid = N_("Switch ASR provider or model")},
    {.name = "scene",
     .alias = "s",
     .target = PaletteKind::Scene,
     .title_msgid = N_("Scene"),
     .desc_msgid = N_("Switch dictation scene")},
    {.name = "proc",
     .alias = "p",
     .target = PaletteKind::Process,
     .title_msgid = N_("Process"),
     .desc_msgid = N_("Manage client processes")},
};

struct ParsedQuery {
  const CommandMeta* command = nullptr;
  std::string terms;
  bool slash_mode = false;
};

std::string LowerAscii(std::string text) {
  std::ranges::transform(text, text.begin(),
                         [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return text;
}

bool MatchesAllTerms(const std::string& haystack, const std::string& terms) {
  if (terms.empty()) {
    return true;
  }
  const std::string lower_hay = LowerAscii(haystack);
  std::istringstream iss(LowerAscii(terms));
  std::string tok;
  while (iss >> tok) {
    if (lower_hay.find(tok) == std::string::npos) {
      return false;
    }
  }
  return true;
}

const CommandMeta* FindCommand(std::string_view token) {
  const std::string lower = LowerAscii(std::string(token));
  for (const auto& cmd : kCommands) {
    if (lower == cmd.name || lower == cmd.alias) {
      return &cmd;
    }
  }
  return nullptr;
}

ParsedQuery ParseQuery(std::string_view raw) {
  ParsedQuery out;
  while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())) != 0) {
    raw.remove_prefix(1);
  }
  if (raw.empty()) {
    return out;
  }
  if (raw.front() == '/') {
    out.slash_mode = true;
    raw.remove_prefix(1);
    std::size_t end = 0;
    while (end < raw.size() && std::isspace(static_cast<unsigned char>(raw[end])) == 0 &&
           raw[end] != '/') {
      ++end;
    }
    if (end > 0) {
      out.command = FindCommand(raw.substr(0, end));
    }
    raw.remove_prefix(end);
  }
  while (!raw.empty() &&
         (std::isspace(static_cast<unsigned char>(raw.front())) != 0 || raw.front() == '/')) {
    raw.remove_prefix(1);
  }
  out.terms = std::string(raw);
  return out;
}

bool IsVisible(const PaletteItem& item, const ParsedQuery& parsed, std::string_view raw_query) {
  if (item.kind == PaletteKind::CommandEntry) {
    if (raw_query.empty()) {
      return true;
    }
    return parsed.slash_mode && parsed.command == nullptr &&
           MatchesAllTerms(item.search_text, parsed.terms);
  }
  if (raw_query.empty()) {
    return false;
  }
  if (parsed.command != nullptr) {
    return item.kind == parsed.command->target && MatchesAllTerms(item.search_text, parsed.terms);
  }
  return !parsed.slash_mode && MatchesAllTerms(item.search_text, parsed.terms);
}

void AppendCommandItems(std::vector<PaletteItem>* items) {
  for (const auto& cmd : kCommands) {
    const std::string text = fmt::sprintf("/%s (/%s)", cmd.name, cmd.alias);
    const std::string desc = _(cmd.desc_msgid);
    items->push_back(PaletteItem{
        .kind = PaletteKind::CommandEntry,
        .id = cmd.name,
        .title = _(cmd.title_msgid),
        .text = text,
        .comment = desc,
        .search_text = std::string(cmd.name) + " " + cmd.alias + " " + desc,
        .provider_id = {},
        .model_id = {},
        .command_token = cmd.name,
        .active = false,
    });
  }
}

void AppendModelItems(const CoreConfig& config, std::vector<PaletteItem>* items) {
  for (const auto& m : vinput::llm::LoadActiveModels(config)) {
    const std::string display = m.provider_id + " / " + m.model;
    items->push_back(PaletteItem{
        .kind = PaletteKind::CommandModel,
        .id = m.full_id,
        .title = display,
        .text = display,
        .comment = m.active_for_command ? _("Cmd-Model *") : _("Cmd-Model"),
        .search_text = m.full_id + " " + m.provider_id + " " + m.model + " model cmd",
        .provider_id = m.provider_id,
        .model_id = m.model,
        .command_token = {},
        .active = m.active_for_command,
    });
  }
}

void AppendAsrItems(const CoreConfig& config, const vinput::registry::I18nMap& i18n_map,
                    std::vector<PaletteItem>* items) {
#if VINPUT_ASR_HAVE_LOCAL_BACKEND
  const std::string local_id = ResolveLocalAsrProviderId(config);
  const bool local_active =
      config.asr.activeProvider.empty() || config.asr.activeProvider == local_id;
  const ModelManager model_mgr;
  for (const auto& m : model_mgr.ListDetailed(CoreConfigView(config).PreferredLocalModel())) {
    if (m.state == ModelState::Broken) {
      continue;
    }
    const bool active = local_active && (m.state == ModelState::Active);
    const std::string display = vinput::registry::LookupTitle(i18n_map, m.id);
    items->push_back(PaletteItem{
        .kind = PaletteKind::Asr,
        .id = m.id,
        .title = display,
        .text = display,
        .comment = active ? _("ASR *") : _("ASR"),
        .search_text = m.id + " " + display + " asr",
        .provider_id = local_id,
        .model_id = m.id,
        .command_token = {},
        .active = active,
    });
  }
#endif
  for (const auto& prov : config.asr.providers) {
    if (std::holds_alternative<LocalAsrProvider>(prov)) {
      continue;
    }
    const std::string pid = AsrProviderId(prov);
    if (pid.empty()) {
      continue;
    }
    const bool active = (pid == config.asr.activeProvider);
    const std::string title = vinput::registry::LookupTitle(i18n_map, pid);
    std::string search_text = pid;
    search_text += ' ';
    search_text += title;
    search_text += " asr";
    items->push_back(PaletteItem{
        .kind = PaletteKind::Asr,
        .id = pid,
        .title = title,
        .text = title,
        .comment = active ? _("ASR *") : _("ASR"),
        .search_text = std::move(search_text),
        .provider_id = pid,
        .model_id = {},
        .command_token = {},
        .active = active,
    });
  }
}

void AppendSceneItems(const CoreConfig& config, std::vector<PaletteItem>* items) {
  for (const auto& scene : config.scenes.definitions) {
    const bool active = (scene.id == config.scenes.activeScene);
    const std::string label = vinput::scene::DisplayLabel(scene);
    items->push_back(PaletteItem{
        .kind = PaletteKind::Scene,
        .id = scene.id,
        .title = label,
        .text = label,
        .comment = active ? _("Scene *") : _("Scene"),
        .search_text = scene.id + " " + label + " scene",
        .provider_id = {},
        .model_id = {},
        .command_token = {},
        .active = active,
    });
  }
}

void AppendClientGroup(const std::vector<ClientSpec>& clients, bool is_trigger,
                       const std::unordered_map<std::string, vinput::dbus::ClientStatus>& statuses,
                       const vinput::registry::I18nMap& i18n_map, std::vector<PaletteItem>* items) {
  for (const auto& client : clients) {
    bool running = false;
    pid_t pid = -1;
    if (const auto it = statuses.find(client.id); it != statuses.end()) {
      running = it->second.running;
      pid = static_cast<pid_t>(it->second.pid);
    } else {
      pid = vinput::client::GetPid(client.id);
      running = (pid > 0);
    }
    const std::string title = vinput::registry::LookupTitle(i18n_map, client.id);
    std::string status = _("stopped");
    if (running) {
      status = (pid > 0) ? fmt::sprintf(_("running (%d)"), pid) : _("running");
    }
    if (client.autoStart) {
      status += _(" [autostart]");
    }
    const std::string tag = is_trigger ? _("[Trigger]") : _("[Receiver]");
    std::string text = tag;
    text += ' ';
    text += title;
    std::string search_text = client.id;
    search_text += ' ';
    search_text += title;
    search_text += is_trigger ? " trigger proc" : " receiver proc";
    items->push_back(PaletteItem{
        .kind = PaletteKind::Process,
        .id = client.id,
        .title = title,
        .text = std::move(text),
        .comment = std::move(status),
        .search_text = std::move(search_text),
        .provider_id = {},
        .model_id = {},
        .command_token = {},
        .active = running,
    });
  }
}

PaletteActionOutcome ExecuteAsr(const PaletteItem& item, const PaletteBackendOps& ops) {
  auto config = LoadCoreConfig();
  const std::string display_title = PaletteItemDisplayTitle(item);
#if !VINPUT_ASR_HAVE_LOCAL_BACKEND
  const auto* prov = CoreConfigView(config).AsrProvider(item.provider_id);
  if (prov != nullptr && std::holds_alternative<LocalAsrProvider>(*prov)) {
    const std::string title = (item.model_id.empty() && !item.title.empty())
                                  ? item.title
                                  : vinput::registry::LoadCachedTitle(item.provider_id);
    return PaletteError{.message = fmt::sprintf(_("ASR provider '%s' is a local provider, which is "
                                                  "not supported in this Lite build."),
                                                title.c_str())};
  }
#endif
  config.asr.activeProvider = item.provider_id;
  if (!item.model_id.empty()) {
    std::string err;
    if (!SetPreferredLocalModel(&config, item.model_id, &err)) {
      return PaletteError{.message = err};
    }
  }
  if (!SaveCoreConfig(config)) {
    return PaletteError{.message = _("Failed to save ASR config.")};
  }
  if (ops.reload_asr) {
    std::string reload_err;
    if (!ops.reload_asr(&reload_err)) {
      return PaletteError{.message =
                              reload_err.empty() ? _("Failed to reload ASR backend.") : reload_err};
    }
  }
  return PaletteDone{
      .message = fmt::sprintf(_("ASR switch requested for '%s'."), display_title.c_str()),
      .updated_scene = {},
  };
}

PaletteActionOutcome ExecuteProcess(const PaletteItem& item, const PaletteBackendOps& ops) {
  bool running = vinput::client::IsRunning(item.id);
  std::vector<vinput::dbus::ClientStatus> statuses;
  if (ops.get_client_statuses && ops.get_client_statuses(&statuses)) {
    const auto it = std::ranges::find_if(statuses, [&](const auto& s) { return s.id == item.id; });
    if (it != statuses.end()) {
      running = it->running;
    }
  }
  const std::string display_title = PaletteItemDisplayTitle(item);
  std::string err;
  if (running) {
    if (!ops.stop_client || !ops.stop_client(item.id, &err)) {
      return PaletteError{.message = err.empty() ? _("Failed to stop client.") : err};
    }
    return PaletteDone{
        .message = fmt::sprintf(_("Client '%s' stopped."), display_title.c_str()),
        .updated_scene = {},
    };
  }
  if (!ops.start_client || !ops.start_client(item.id, &err)) {
    return PaletteError{.message = err.empty() ? _("Failed to start client.") : err};
  }
  return PaletteDone{
      .message = fmt::sprintf(_("Client '%s' started."), display_title.c_str()),
      .updated_scene = {},
  };
}

} // namespace

void PaletteSession::Reload(const std::vector<vinput::dbus::ClientStatus>* cached_statuses) {
  ReloadFromConfig(LoadCoreConfig(), cached_statuses);
}

void PaletteSession::ReloadFromConfig(
    const CoreConfig& config, const std::vector<vinput::dbus::ClientStatus>* cached_statuses) {
  items_.clear();
  AppendCommandItems(&items_);

  const auto i18n_map =
      vinput::registry::LoadMergedCachedI18nMap(vinput::registry::DetectPreferredLocale(), nullptr);

  AppendModelItems(config, &items_);
  AppendAsrItems(config, i18n_map, &items_);
  AppendSceneItems(config, &items_);

  std::unordered_map<std::string, vinput::dbus::ClientStatus> status_map;
  if (cached_statuses != nullptr) {
    for (const auto& st : *cached_statuses) {
      status_map.emplace(st.id, st);
    }
  }
  AppendClientGroup(config.triggers, true, status_map, i18n_map, &items_);
  AppendClientGroup(config.receivers, false, status_map, i18n_map, &items_);
  RefreshFilter();
}

void PaletteSession::SetQuery(std::string query) {
  query_ = std::move(query);
  RefreshFilter();
}

void PaletteSession::Clear() {
  query_.clear();
  filtered_indices_.clear();
}

void PaletteSession::RefreshFilter() {
  const ParsedQuery parsed = ParseQuery(query_);
  filtered_indices_.clear();
  for (std::size_t i = 0; i < items_.size(); ++i) {
    if (IsVisible(items_[i], parsed, query_)) {
      filtered_indices_.push_back(i);
    }
  }
}

const PaletteItem* PaletteSession::VisibleItem(std::size_t visible_index) const noexcept {
  if (visible_index >= filtered_indices_.size()) {
    return nullptr;
  }
  return &items_[filtered_indices_[visible_index]];
}

int PaletteSession::ActiveVisibleIndex() const noexcept {
  for (std::size_t i = 0; i < filtered_indices_.size(); ++i) {
    if (items_[filtered_indices_[i]].active) {
      return static_cast<int>(i);
    }
  }
  return 0;
}

int PaletteSession::FindVisibleIndex(PaletteKind kind, std::string_view id) const noexcept {
  for (std::size_t i = 0; i < filtered_indices_.size(); ++i) {
    const auto& item = items_[filtered_indices_[i]];
    if (item.kind == kind && item.id == id) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

std::string PaletteSession::MenuTitle() const {
  const ParsedQuery parsed = ParseQuery(query_);
  if (parsed.command != nullptr) {
    std::string title = _(parsed.command->title_msgid);
    if (!parsed.terms.empty()) {
      return title + ": " + parsed.terms;
    }
    return title;
  }
  if (!parsed.slash_mode && !parsed.terms.empty()) {
    return fmt::sprintf(_("Search: %s"), parsed.terms.c_str());
  }
  return _("Command Palette");
}

PaletteActionOutcome PaletteSession::ExecuteVisible(std::size_t visible_index,
                                                    const PaletteBackendOps& ops) const {
  const PaletteItem* item = VisibleItem(visible_index);
  if (item == nullptr) {
    return PaletteDone{.message = {}, .updated_scene = {}};
  }
  switch (item->kind) {
  case PaletteKind::CommandEntry:
    return PaletteContinueQuery{.next_query = "/" + item->command_token + " "};
  case PaletteKind::Asr:
    return ExecuteAsr(*item, ops);
  case PaletteKind::Scene: {
    auto config = LoadCoreConfig();
    config.scenes.activeScene = item->id;
    if (!SaveCoreConfig(config)) {
      return PaletteError{.message = _("Failed to save scene config.")};
    }
    return PaletteDone{
        .message =
            fmt::sprintf(_("Scene switched to '%s'."), PaletteItemDisplayTitle(*item).c_str()),
        .updated_scene = item->id,
    };
  }
  case PaletteKind::CommandModel: {
    auto config = LoadCoreConfig();
    std::string err;
    if (!vinput::llm::SetActiveCommandModel(&config, item->provider_id, item->model_id, &err)) {
      return PaletteError{.message = err.empty() ? _("Failed to set command model.") : err};
    }
    return PaletteDone{
        .message = fmt::sprintf(_("Command model set to '%s / %s'."), item->provider_id.c_str(),
                                item->model_id.c_str()),
        .updated_scene = {},
    };
  }
  case PaletteKind::Process:
    return ExecuteProcess(*item, ops);
  }
  return PaletteDone{.message = {}, .updated_scene = {}};
}

std::string PaletteItemDisplayTitle(const PaletteItem& item) {
  if (!item.title.empty()) {
    return item.title;
  }
  if (!item.text.empty()) {
    return item.text;
  }
  return item.id;
}

void AppendCodepointUtf8(std::uint32_t cp, std::string* out) {
  if (out == nullptr || cp < 0x20U || cp == 0x7FU || cp > 0x10FFFFU) {
    return;
  }
  if (cp <= 0x7FU) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFU) {
    out->push_back(static_cast<char>(0xC0U | (cp >> 6U)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0xFFFFU) {
    out->push_back(static_cast<char>(0xE0U | (cp >> 12U)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out->push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

} // namespace vinput::frontend
