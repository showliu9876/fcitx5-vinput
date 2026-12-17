#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <string>
#include <vector>

#include "common/config/core_config_types.h"
#include "common/utils/file_utils.h"

#include "config.h"
#include "daemon/asr/runtime/backend_factory.h"
#include "daemon/asr/runtime/recognition_contract.h"

namespace fs = std::filesystem;

namespace {

void AssertTrue(bool condition, const char* message, const char* file, int line) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s at %s:%d\n", message, file, line);
    std::abort();
  }
}

#define TEST_ASSERT(cond) AssertTrue((cond), #cond, __FILE__, __LINE__)

struct ScopedEnvVar {
  std::string name;
  std::string previous;
  bool had_previous = false;

  ScopedEnvVar(std::string key, const std::string& value) : name(std::move(key)) {
    if (const char* old = std::getenv(name.c_str()); old != nullptr) {
      had_previous = true;
      previous = old;
    }
    setenv(name.c_str(), value.c_str(), 1);
  }

  ~ScopedEnvVar() {
    if (had_previous) {
      setenv(name.c_str(), previous.c_str(), 1);
    } else {
      unsetenv(name.c_str());
    }
  }

  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

void WriteFile(const fs::path& path, const std::string& content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
  out.close();
  TEST_ASSERT(fs::exists(path));
}

CoreConfig MakeLocalConfig(const std::string& model_id) {
  CoreConfig config;
  config.asr.activeProvider = "local-whispercpp";
  config.asr.vad.enabled = false;
  LocalAsrProvider provider;
  provider.id = "local-whispercpp";
  provider.model = model_id;
  provider.timeoutMs = 60000;
  config.asr.providers.push_back(std::move(provider));
  return config;
}

void TestFactoryDispatchAndCorruptModel() {
  std::string temp_err;
  auto temp_dir = vinput::file::ScopedTempDir::Create("", ".tmp-vinput-whispercpp-", &temp_err);
  TEST_ASSERT(temp_dir != nullptr);

  const fs::path xdg_data = fs::weakly_canonical(temp_dir->Path());
  const fs::path model_dir = xdg_data / "vinput" / "models" / "whispercpp" / "dummy-q5k";
  fs::create_directories(model_dir);
  WriteFile(model_dir / "corrupt.bin", "not-a-valid-ggml-binary");
  WriteFile(model_dir / "vinput-model.json",
            R"json({
  "backend": "whispercpp-offline",
  "runtime": "offline",
  "family": "whisper",
  "language": "zh",
  "supports_hotwords": false,
  "model": {
    "num_threads": 2,
    "whisper": {
      "model": "corrupt.bin",
      "language": "zh",
      "use_gpu": false
    }
  }
})json");

  const ScopedEnvVar env_guard("XDG_DATA_HOME", xdg_data.string());
  const CoreConfig config = MakeLocalConfig("model.whispercpp.dummy-q5k");

  vinput::daemon::asr::BackendDescriptor descriptor;
  std::string error;
#if VINPUT_ENABLE_WHISPERCPP
  // Describe must succeed without loading the weight file.
  TEST_ASSERT(vinput::daemon::asr::DescribeActiveBackend(config, &descriptor, &error));
  TEST_ASSERT(descriptor.backend_id == "whispercpp-offline");
  TEST_ASSERT(descriptor.capabilities.audio_delivery_mode ==
              vinput::daemon::asr::AudioDeliveryMode::Buffered);
  TEST_ASSERT(!descriptor.capabilities.supports_streaming);
  TEST_ASSERT(!descriptor.capabilities.supports_partial_results);
  TEST_ASSERT(!descriptor.capabilities.requires_network);

  // Warmup and CreateSession must reject the corrupted weight file cleanly.
  auto backend = vinput::daemon::asr::CreateBackend(config, &error);
  TEST_ASSERT(backend != nullptr);
  TEST_ASSERT(!backend->Warmup(&error));
  TEST_ASSERT(!error.empty());
  error.clear();
  TEST_ASSERT(backend->CreateSession(&error) == nullptr);
  TEST_ASSERT(!error.empty());
#else
  TEST_ASSERT(!vinput::daemon::asr::DescribeActiveBackend(config, &descriptor, &error));
  TEST_ASSERT(!error.empty());
#endif
}

#if VINPUT_ENABLE_WHISPERCPP
std::vector<int16_t> LoadPcm16FromWav(const fs::path& wav_path) {
  std::ifstream in(wav_path, std::ios::binary);
  TEST_ASSERT(in.is_open());
  std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  TEST_ASSERT(bytes.size() > 44);
  // Locate the "data" chunk header.
  std::size_t pos = 12;
  while (pos + 8 <= bytes.size()) {
    uint32_t chunk_size = 0;
    std::memcpy(&chunk_size, bytes.data() + pos + 4, sizeof(chunk_size));
    if (std::memcmp(bytes.data() + pos, "data", 4) == 0) {
      const std::size_t data_offset = pos + 8;
      const std::size_t avail = std::min<std::size_t>(chunk_size, bytes.size() - data_offset);
      const std::size_t n_samples = avail / sizeof(int16_t);
      std::vector<int16_t> pcm(n_samples);
      std::memcpy(pcm.data(), bytes.data() + data_offset, n_samples * sizeof(int16_t));
      return pcm;
    }
    pos += 8 + chunk_size + (chunk_size % 2);
  }
  TEST_ASSERT(false);
  return {};
}

void MaybeTestRealModelEndToEnd() {
  const char* model_id = std::getenv("VINPUT_TEST_WHISPERCPP_MODEL_ID");
  const char* wav_path = std::getenv("VINPUT_TEST_WHISPERCPP_WAV");
  if (model_id == nullptr || wav_path == nullptr || *model_id == '\0' || *wav_path == '\0') {
    return;
  }

  const CoreConfig config = MakeLocalConfig(model_id);
  std::string error;
  auto backend = vinput::daemon::asr::CreateBackend(config, &error);
  TEST_ASSERT(backend != nullptr);
  TEST_ASSERT(backend->Warmup(&error));

  const auto pcm = LoadPcm16FromWav(wav_path);
  TEST_ASSERT(!pcm.empty());

  auto run_once = [&]() -> std::string {
    std::string sess_err;
    auto session = backend->CreateSession(&sess_err);
    TEST_ASSERT(session != nullptr);
    TEST_ASSERT(session->PushAudio(pcm, &sess_err));
    TEST_ASSERT(session->Finish(&sess_err));
    const auto events = session->PollEvents();
    std::string final_text;
    bool saw_completed = false;
    for (const auto& ev : events) {
      if (ev.kind == vinput::daemon::asr::RecognitionEventKind::FinalText) {
        final_text += ev.text;
      } else if (ev.kind == vinput::daemon::asr::RecognitionEventKind::Completed) {
        saw_completed = true;
      }
    }
    TEST_ASSERT(saw_completed);
    return final_text;
  };

  // Run twice on the same warmed backend to verify reuse and state isolation.
  const std::string first = run_once();
  const std::string second = run_once();
  TEST_ASSERT(!first.empty());
  TEST_ASSERT(first == second);
  std::printf("E2E transcript (%s): %s\n", model_id, first.c_str());

  // Verify Cancel + short audio produce no stale text.
  auto cancelled = backend->CreateSession(&error);
  TEST_ASSERT(cancelled != nullptr);
  TEST_ASSERT(cancelled->PushAudio(pcm, &error));
  cancelled->Cancel();
  const auto cancel_events = cancelled->PollEvents();
  for (const auto& ev : cancel_events) {
    TEST_ASSERT(ev.kind != vinput::daemon::asr::RecognitionEventKind::FinalText);
  }
}
#endif

} // namespace

int main() {
  TestFactoryDispatchAndCorruptModel();
#if VINPUT_ENABLE_WHISPERCPP
  MaybeTestRealModelEndToEnd();
#endif
  std::printf("All test_whispercpp_backend cases passed successfully.\n");
  return 0;
}
