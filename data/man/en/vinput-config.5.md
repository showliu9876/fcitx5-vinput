---
title: VINPUT-CONFIG
section: 5
header: fcitx5-vinput File Formats
footer: fcitx5-vinput
...

# NAME
vinput-config - Configuration format and options for fcitx5-vinput

# DESCRIPTION
**fcitx5-vinput** stores its configuration in *~/.config/vinput/config.json*, covering audio capture, ASR engines, LLM providers, postprocessing scenes, live preview, and unified hotkeys shared across Fcitx5, Fcitx4, and IBus.

# CONFIG.JSON STRUCTURE

The core configuration file is JSON-formatted with top-level sections including **global**, **asr**, **llm**, **scenes**, **preview**, and **hotkeys**.

## GLOBAL SECTION
Controls runtime audio environment and capture settings.

```json
"global": {
  "capture_device": "default",
  "duck_output_while_recording": false,
  "duck_output_volume": 0.25
}
```

**capture_device** (*string*)
:   PulseAudio / `pipewire-pulse` capture source name, or `"default"`.

**duck_output_while_recording** (*boolean*)
:   Whether to lower default sink output volume via `libpulse` while recording.

**duck_output_volume** (*float*, `0.0` - `1.0`)
:   Target volume fraction when ducking is active (`0.25` = 25% original volume).

## ASR SECTION
Configures offline and cloud speech recognition engines.

```json
"asr": {
  "active_provider": "sherpa-onnx",
  "normalize_audio": true,
  "input_gain": 1.0,
  "vad": {
    "enabled": true,
    "threshold": 0.5,
    "min_speech_duration": 0.15,
    "speech_pad_ms": 300
  },
  "providers": [ ... ]
}
```

**active_provider** (*string*)
:   ID of the active ASR provider. Use `"sherpa-onnx"` for the offline local engine.

**normalize_audio** (*boolean*)
:   Normalize input audio waveforms before recognition.

**input_gain** (*float*)
:   Software recording volume multiplier.

**vad.enabled** (*boolean*)
:   Enable Voice Activity Detection to drop leading and trailing silence.

## LLM SECTION
Defines OpenAI-compatible API endpoints.

```json
"llm": {
  "providers": [
    {
      "id": "groq",
      "base_url": "https://api.groq.com/openai/v1",
      "api_key": "YOUR_API_KEY",
      "extra_body": {}
    }
  ],
  "adapters": [
    {
      "id": "my-adapter",
      "command": "python3",
      "args": ["/path/to/entry.py"]
    }
  ]
}
```

**providers[].api_key** (*string*)
:   API key for accessing the provider. Supports environment variable interpolation (e.g. `"${OPENAI_API_KEY}"` or `"{{env.OPENAI_API_KEY}}"`), resolving dynamically at runtime to avoid storing plaintext secrets in `config.json`. Variables can be injected via `~/.config/environment.d/` or desktop session environments.

## SCENES SECTION
Defines prompt templates and candidate counts for text rewriting.

```json
"scenes": {
  "active_scene": "__raw__",
  "definitions": [
    {
      "id": "__raw__",
      "count": 0
    },
    {
      "id": "default",
      "label": "Default Polish",
      "prompt": "Fix spelling and punctuation while keeping original meaning.",
      "provider_id": "groq",
      "model": "llama-3.3-70b-versatile",
      "context_lines": 3,
      "count": 5
    }
  ]
}
```

**active_scene** (*string*)
:   ID of the currently selected scene. `__raw__` skips LLM post-processing.

**context_lines** (*integer*)
:   Number of preceding input lines sent to the LLM as conversational context.

**count** (*integer*, `0` - `9`)
:   Maximum LLM candidate count. Maximum number of rewritten candidates requested from the LLM (set to `0` to disable LLM for this scene). Candidates are deduplicated with the raw ASR transcript. If only 1 distinct candidate remains, it commits directly to screen; if distinct choices exist, a candidate menu is shown defaulting to option 1 (the raw ASR transcript when `raw_cand` is true, followed by rewrite candidates).

**raw_cand** (*boolean*, default `true`)
:   Whether to include the raw speech transcript in candidate options. When disabled (`false`), the candidate choices only contain LLM/adapter rewrites, committing directly if only 1 result exists.

**raw_prev** (*boolean*, default `true`)
:   Whether to preview the raw transcript in the floating panel during postprocessing and allow pressing Enter to use it immediately. When disabled (`false`), postprocessing remains as a compact single line without expanding the lower transcript box, eliminating visual flicker for fast local adapters.

# HOTKEYS SECTION

All frontends (Fcitx5, Fcitx4, and IBus) read keybindings and trigger mode from the top-level **hotkeys** object in *~/.config/vinput/config.json*, using canonical X11/XKB keysym names with optional `Control+`, `Alt+`, `Shift+`, and `Super+` modifiers.

```json
"hotkeys": {
  "trigger_mode": "both",
  "trigger_keys": ["Alt_R"],
  "command_keys": ["Control_R"],
  "menu_keys": ["Shift_R"],
  "page_prev_keys": ["Page_Up", "KP_Page_Up"],
  "page_next_keys": ["Page_Down", "KP_Page_Down"]
}
```

**trigger_mode** (*enum: "tap", "hold", "both"*)
:   Trigger activation mode. `"tap"` toggles recording; `"hold"` records while key is pressed; `"both"` enables tap-to-toggle and hold-to-talk (default: `"both"`).

**trigger_keys** (*string array*)
:   Keys used to trigger voice recording (default: `["Alt_R"]`).

**command_keys** (*string array*)
:   Keys used to record a voice command on selected text (default: `["Control_R"]`).

**menu_keys** (*string array*)
:   Keys used to open the unified command palette (default: `["Shift_R"]`).

**page_prev_keys** (*string array*)
:   Keys for paging backward in the command palette and candidate menus (default: `["Page_Up", "KP_Page_Up"]`).

**page_next_keys** (*string array*)
:   Keys for paging forward in the command palette and candidate menus (default: `["Page_Down", "KP_Page_Down"]`).

Legacy per-frontend INI files (*vinput.conf*, *fcitx-vinput.config*, *ibus.conf*) are no longer read for hotkeys. Use **vinput-gui** (**General → Hotkeys**) to edit and capture bindings graphically; Fcitx5's addon settings button and IBus's engine setup button both launch **vinput-gui**.

# FILES
*~/.config/vinput/config.json*
:   User core configuration file.

*~/.var/app/org.fcitx.Fcitx5/config/vinput/config.json*
:   Configuration path when running inside Flatpak.

# SEE ALSO
**vinput**(1), **vinput-daemon**(1), **fcitx5**(1)
