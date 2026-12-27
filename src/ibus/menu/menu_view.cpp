#include "ibus/menu/menu_view.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fmt/printf.h>
#include <glib-object.h>
#include <glib.h>
#include <ibus.h>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/palette_core.h"
#include "common/frontend/palette_session.h"
#include "common/i18n.h"

#include "ibus/config/ibus_config.h"
#include "ibus/core/engine_state.h"
#include "ibus/dbus/dbus_client.h"

namespace vinput::ibus {

namespace {

using vinput::frontend::AppendCodepointUtf8;
using vinput::frontend::PaletteBackendOps;
using vinput::frontend::PaletteContinueQuery;
using vinput::frontend::PaletteDone;
using vinput::frontend::PaletteError;
using vinput::frontend::PaletteKind;

constexpr guint kMenuPageSize = 9;
constexpr guint kTextBlockingModMask = IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_SUPER_MASK;

struct FocusIdentity {
  PaletteKind kind = PaletteKind::Scene;
  std::string id;
};

IBusLookupTable* EnsureLookupTable(EngineState* state) {
  if (!state->lookup_table) {
    IBusLookupTable* raw = ibus_lookup_table_new(kMenuPageSize, 0, TRUE, TRUE);
    g_object_ref_sink(raw);
    ibus_lookup_table_set_orientation(raw, IBUS_ORIENTATION_VERTICAL);
    state->lookup_table.reset(raw);
  }
  ibus_lookup_table_clear(state->lookup_table.get());
  return state->lookup_table.get();
}

PaletteBackendOps MakeBackendOps(DbusClient* dbus) {
  PaletteBackendOps ops;
  if (dbus == nullptr) {
    return ops;
  }
  ops.reload_asr = [dbus](std::string* err) { return dbus->ReloadAsrBackend(err); };
  ops.start_client = [dbus](const std::string& id, std::string* err) {
    return dbus->StartClient(id, err);
  };
  ops.stop_client = [dbus](const std::string& id, std::string* err) {
    return dbus->StopClient(id, err);
  };
  ops.get_client_statuses = [dbus](std::vector<vinput::dbus::ClientStatus>* out) {
    return dbus->GetClientStatuses(out);
  };
  return ops;
}

void PresentMenuHeader(IBusEngine* engine, const EngineState* state) {
  if (state->menu_mode == MenuMode::Palette) {
    std::string title = state->palette.MenuTitle();
    if (!state->palette.Query().empty()) {
      title += " [";
      title += state->palette.Query();
      title += ']';
    }
    UpdatePreedit(engine, title);
  } else if (state->menu_mode == MenuMode::Result) {
    UpdatePreedit(engine, fmt::sprintf(_("Choose Result (%zu)"), state->result_candidates.size()));
  }
  if (state->lookup_table) {
    const gboolean visible =
        ibus_lookup_table_get_number_of_candidates(state->lookup_table.get()) > 0 ? TRUE : FALSE;
    ibus_engine_update_lookup_table(engine, state->lookup_table.get(), visible);
  }
}

void RebuildPaletteMenuWithFocus(IBusEngine* engine, EngineState* state, int fallback_focus,
                                 const FocusIdentity* target_identity) {
  IBusLookupTable* table = EnsureLookupTable(state);
  const std::size_t count = state->palette.VisibleCount();
  int focus_index = state->palette.ActiveVisibleIndex();
  if (count > 0) {
    const int matched =
        target_identity != nullptr
            ? state->palette.FindVisibleIndex(target_identity->kind, target_identity->id)
            : -1;
    if (matched >= 0) {
      focus_index = matched;
    } else if (fallback_focus >= 0) {
      focus_index = std::min(fallback_focus, static_cast<int>(count - 1));
    }
  }

  for (std::size_t i = 0; i < count; ++i) {
    const auto* item = state->palette.VisibleItem(i);
    if (item == nullptr) {
      continue;
    }
    std::string display = item->text;
    if (!item->comment.empty()) {
      display += "  ";
      display += item->comment;
    }
    ibus_lookup_table_append_candidate(table, ibus_text_new_from_string(display.c_str()));
  }
  if (count > 0) {
    ibus_lookup_table_set_cursor_pos(table, static_cast<guint>(std::max(0, focus_index)));
  }

  state->menu_mode = MenuMode::Palette;
  PresentMenuHeader(engine, state);
}

void ActivateMenuIndex(IBusEngine* engine, EngineState* state, guint index) {
  if (state->menu_mode == MenuMode::Result) {
    if (index >= state->result_candidates.size()) {
      return;
    }
    const std::string chosen = state->result_candidates[index].text;
    CloseMenu(engine, state);
    CommitText(engine, chosen);
    return;
  }

  if (state->menu_mode != MenuMode::Palette || index >= state->palette.VisibleCount()) {
    return;
  }
  const auto outcome =
      state->palette.ExecuteVisible(index, MakeBackendOps(state->dbus_client.get()));
  if (const auto* cont = std::get_if<PaletteContinueQuery>(&outcome)) {
    state->palette.SetQuery(cont->next_query);
    RebuildPaletteMenuWithFocus(engine, state, -1, nullptr);
    return;
  }
  if (const auto* done = std::get_if<PaletteDone>(&outcome)) {
    if (!done->updated_scene.empty()) {
      state->active_scene = done->updated_scene;
    }
    CloseMenu(engine, state);
    return;
  }
  const auto* err = std::get_if<PaletteError>(&outcome);
  CloseMenu(engine, state);
  if (err != nullptr && !err->message.empty()) {
    UpdatePreedit(engine, err->message);
  }
}

bool HandleMenuNavigationKey(IBusEngine* engine, EngineState* state, guint keyval,
                             guint modifiers) {
  if (!state->lookup_table) {
    return false;
  }
  IBusLookupTable* table = state->lookup_table.get();
  if (keyval == IBUS_KEY_Up) {
    ibus_lookup_table_cursor_up(table);
    PresentMenuHeader(engine, state);
    return true;
  }
  if (keyval == IBUS_KEY_Down) {
    ibus_lookup_table_cursor_down(table);
    PresentMenuHeader(engine, state);
    return true;
  }
  if (MatchesHotkey(keyval, modifiers, state->config.page_prev_keys, false)) {
    ibus_lookup_table_page_up(table);
    PresentMenuHeader(engine, state);
    return true;
  }
  if (MatchesHotkey(keyval, modifiers, state->config.page_next_keys, false)) {
    ibus_lookup_table_page_down(table);
    PresentMenuHeader(engine, state);
    return true;
  }
  if (keyval == IBUS_KEY_Return || keyval == IBUS_KEY_KP_Enter) {
    ActivateMenuIndex(engine, state, ibus_lookup_table_get_cursor_pos(table));
    return true;
  }
  if ((modifiers & kTextBlockingModMask) == 0 && keyval >= IBUS_KEY_1 && keyval <= IBUS_KEY_9) {
    const guint page_size = ibus_lookup_table_get_page_size(table);
    const guint cursor = ibus_lookup_table_get_cursor_pos(table);
    const guint page_start = (cursor / page_size) * page_size;
    ActivateMenuIndex(engine, state, page_start + (keyval - IBUS_KEY_1));
    return true;
  }
  return false;
}

bool HandlePaletteTextInput(IBusEngine* engine, EngineState* state, guint keyval, guint modifiers) {
  if (keyval == IBUS_KEY_BackSpace) {
    if (!state->palette.Query().empty()) {
      std::string next = state->palette.Query();
      vinput::frontend::PopLastUtf8Char(&next);
      state->palette.SetQuery(std::move(next));
      RebuildPaletteMenuWithFocus(engine, state, -1, nullptr);
    }
    return true;
  }
  if ((modifiers & kTextBlockingModMask) != 0 || IsModifierKeyval(keyval)) {
    return false;
  }
  const gunichar cp = ibus_keyval_to_unicode(keyval);
  if (cp < 0x20U || cp == 0x7FU) {
    return false;
  }
  std::string next = state->palette.Query();
  AppendCodepointUtf8(static_cast<std::uint32_t>(cp), &next);
  state->palette.SetQuery(std::move(next));
  RebuildPaletteMenuWithFocus(engine, state, -1, nullptr);
  return true;
}

} // namespace

void CloseMenu(IBusEngine* engine, EngineState* state) {
  if (state == nullptr || state->menu_mode == MenuMode::None) {
    return;
  }
  state->menu_mode = MenuMode::None;
  state->menu_key_pending = false;
  state->palette.Clear();
  state->result_candidates.clear();
  ibus_engine_hide_lookup_table(engine);
  ibus_engine_hide_preedit_text(engine);
}

void OpenPaletteMenu(IBusEngine* engine, EngineState* state) {
  if (state == nullptr) {
    return;
  }
  state->palette.SetQuery({});
  state->palette.Reload(nullptr);
  RebuildPaletteMenuWithFocus(engine, state, -1, nullptr);
  if (state->dbus_client) {
    state->dbus_client->QueryClientStatuses();
  }
}

void OpenResultMenu(IBusEngine* engine, EngineState* state,
                    const vinput::result::Payload& payload) {
  if (state == nullptr) {
    return;
  }
  state->result_candidates = payload.candidates;
  IBusLookupTable* table = EnsureLookupTable(state);
  for (const auto& cand : state->result_candidates) {
    std::string display = cand.text;
    if (cand.source == vinput::result::kSourceRaw) {
      display += "  [";
      display += _("Original");
      display += ']';
    } else if (cand.source == vinput::result::kSourceAsr) {
      display += "  [";
      display += _("Voice Command");
      display += ']';
    }
    ibus_lookup_table_append_candidate(table, ibus_text_new_from_string(display.c_str()));
  }
  if (!state->result_candidates.empty()) {
    ibus_lookup_table_set_cursor_pos(table, 0);
  }
  state->menu_mode = MenuMode::Result;
  PresentMenuHeader(engine, state);
}

void HandleClientStatuses(IBusEngine* engine, EngineState* state,
                          const std::vector<vinput::dbus::ClientStatus>& statuses) {
  if (state == nullptr || state->menu_mode != MenuMode::Palette) {
    return;
  }
  int prev_focus = -1;
  FocusIdentity target{};
  bool has_target = false;
  if (state->lookup_table &&
      ibus_lookup_table_get_number_of_candidates(state->lookup_table.get()) > 0) {
    const guint cursor = ibus_lookup_table_get_cursor_pos(state->lookup_table.get());
    prev_focus = static_cast<int>(cursor);
    if (const auto* item = state->palette.VisibleItem(cursor)) {
      target = FocusIdentity{.kind = item->kind, .id = item->id};
      has_target = true;
    }
  }
  state->palette.Reload(&statuses);
  RebuildPaletteMenuWithFocus(engine, state, prev_focus, has_target ? &target : nullptr);
}

void ActivateMenuCandidate(IBusEngine* engine, EngineState* state, guint page_index) {
  if (state == nullptr || state->menu_mode == MenuMode::None || !state->lookup_table) {
    return;
  }
  IBusLookupTable* table = state->lookup_table.get();
  const guint page_size = ibus_lookup_table_get_page_size(table);
  const guint cursor = ibus_lookup_table_get_cursor_pos(table);
  const guint page_start = (cursor / page_size) * page_size;
  ActivateMenuIndex(engine, state, page_start + page_index);
}

namespace {

gboolean HandleMenuKeyRelease(IBusEngine* engine, EngineState* state, guint keyval,
                              guint modifiers) {
  const bool should_close =
      state->menu_key_pending && MatchesHotkey(keyval, modifiers, state->config.menu_keys, true);
  state->menu_key_pending = false;
  if (should_close) {
    CloseMenu(engine, state);
  }
  return TRUE;
}

} // namespace

gboolean HandleMenuKeyEvent(IBusEngine* engine, EngineState* state, guint keyval, guint modifiers,
                            gboolean is_release) {
  if (state == nullptr || state->menu_mode == MenuMode::None) {
    return FALSE;
  }
  if (is_release != FALSE) {
    return HandleMenuKeyRelease(engine, state, keyval, modifiers);
  }

  if (MatchesHotkey(keyval, modifiers, state->config.menu_keys, false)) {
    if (IsPureModifierPress(keyval, modifiers)) {
      state->menu_key_pending = true;
      return FALSE;
    }
    CloseMenu(engine, state);
    return TRUE;
  }
  state->menu_key_pending = false;

  if (keyval == IBUS_KEY_Escape) {
    if (state->menu_mode == MenuMode::Palette && !state->palette.Query().empty()) {
      state->palette.SetQuery({});
      RebuildPaletteMenuWithFocus(engine, state, -1, nullptr);
      return TRUE;
    }
    CloseMenu(engine, state);
    return TRUE;
  }

  if (HandleMenuNavigationKey(engine, state, keyval, modifiers)) {
    return TRUE;
  }
  if (state->menu_mode == MenuMode::Palette) {
    HandlePaletteTextInput(engine, state, keyval, modifiers);
  }
  return TRUE;
}

} // namespace vinput::ibus
