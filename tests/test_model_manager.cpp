#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <glaze/json/json_t.hpp>
#include <ios>
#include <memory>
#include <string>

#include "common/asr/model_manager.h"
#include "common/asr/selection.h"
#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/registry/registry_models.h"
#include "common/utils/expected.h"
#include "common/utils/file_utils.h"

#include "config.h"

namespace fs = std::filesystem;

namespace {

void AssertTrue(bool condition, const char* message, const char* file, int line) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s at %s:%d\n", message, file, line);
    std::abort();
  }
}

#define TEST_ASSERT(cond) AssertTrue((cond), #cond, __FILE__, __LINE__)

// RAII guard for a unique temporary model base directory.
struct TempBaseDir {
  std::unique_ptr<vinput::file::ScopedTempDir> holder;
  fs::path path;

  TempBaseDir() {
    std::string error;
    holder = vinput::file::ScopedTempDir::Create("", ".tmp-vinput-model-manager-", &error);
    TEST_ASSERT(holder != nullptr);
    // Canonicalize so that symlinked temp roots (e.g. /tmp on some distros)
    // match the canonical paths produced by model metadata resolution.
    path = fs::weakly_canonical(holder->Path());
  }

  ~TempBaseDir() = default;

  TempBaseDir(const TempBaseDir&) = delete;
  TempBaseDir& operator=(const TempBaseDir&) = delete;
  TempBaseDir(TempBaseDir&&) = delete;
  TempBaseDir& operator=(TempBaseDir&&) = delete;
};

void WriteFile(const fs::path& path, const std::string& content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
  out.close();
  TEST_ASSERT(fs::exists(path));
}

// Creates base/<engine>/<name>/ with a valid vinput-model.json, tokens and a
// model weight file. Returns the model id (model.<engine>.<name>).
std::string CreateValidModel(const fs::path& base, const std::string& engine,
                             const std::string& name) {
  const fs::path dir = base / engine / name;
  fs::create_directories(dir);
  WriteFile(dir / "tokens.txt", "<blk> 0\n");
  WriteFile(dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "language": "zh",
  "supports_hotwords": true,
  "size_bytes": 42,
  "model": {
    "tokens": "tokens.txt",
    "transducer": {"encoder": "encoder.onnx", "decoder": "decoder.onnx", "joiner": "joiner.onnx"}
  }
})json");
  return "model." + engine + "." + name;
}

void TestAsrSelection() {
  using vinput::asr::ApplySelection;
  const TempBaseDir temp;
  const ModelManager models(temp.path.string());
  const auto id = CreateValidModel(temp.path, "sherpa", "test");
  CoreConfig config;
  CommandAsrProvider command;
  command.id = "custom.streaming";
  command.command = "test";
  LocalAsrProvider local;
  local.id = "local";
  local.hotwordsFile = "custom.txt";
  local.model = "previous";
  config.asr.providers = {command, local};
  TEST_ASSERT(ApplySelection(config, command.id, models).has_value());
  TEST_ASSERT(!ApplySelection(config, local.id, models));
  TEST_ASSERT(!ApplySelection(config, "unknown", models));
  TEST_ASSERT(!ApplySelection(config, "sherpa-onnx", models));
  TEST_ASSERT(!ApplySelection(config, "model.sherpa", models));
  TEST_ASSERT(!ApplySelection(config, "model.sherpa.missing", models));
  TEST_ASSERT(config.asr.activeProvider == command.id);
  TEST_ASSERT(CoreConfigView(config).PreferredLocalModel() == "previous");
#if VINPUT_ASR_HAVE_LOCAL_BACKEND
  TEST_ASSERT(ApplySelection(config, id, models).has_value());
  TEST_ASSERT(config.asr.activeProvider == local.id);
  TEST_ASSERT(CoreConfigView(config).PreferredLocalModel() == id);
  TEST_ASSERT(std::get<LocalAsrProvider>(config.asr.providers.back()).hotwordsFile == "custom.txt");
#else
  TEST_ASSERT(!ApplySelection(config, id, models));
#endif
  command.id = id;
  config.asr.providers.emplace_back(command);
  TEST_ASSERT(!ApplySelection(config, id, models));
}

void TestBrokenModelSelection() {
  const TempBaseDir temp;
  const ModelManager models(temp.path.string());
  const auto id = CreateValidModel(temp.path, "sherpa", "broken");
  WriteFile(temp.path / "sherpa" / "broken" / "vinput-model.json", "{}");
  CoreConfig config;
  LocalAsrProvider local;
  local.id = "local";
  config.asr.providers = {local};
  TEST_ASSERT(!vinput::asr::ApplySelection(config, id, models));
  TEST_ASSERT(config.asr.activeProvider.empty());
}

void TestModelIdPathMapping() {
  TEST_ASSERT(ModelManager::RelativePathForId("model.sherpa.zipformer") ==
              fs::path("sherpa") / "zipformer");
  TEST_ASSERT(ModelManager::RelativePathForId("model.a.b.c") == fs::path("a") / "b.c");
  TEST_ASSERT(ModelManager::RelativePathForId("").empty());
  TEST_ASSERT(ModelManager::RelativePathForId("model").empty());
  TEST_ASSERT(ModelManager::RelativePathForId("model.only").empty());
  TEST_ASSERT(ModelManager::RelativePathForId("model.a..b").empty());
  TEST_ASSERT(ModelManager::RelativePathForId("model/a/b").empty());

  TEST_ASSERT(ModelManager::IdFromRelativePath(fs::path("sherpa") / "zipformer") ==
              "model.sherpa.zipformer");
  TEST_ASSERT(ModelManager::IdFromRelativePath(fs::path("sherpa")).empty());
  TEST_ASSERT(ModelManager::IdFromRelativePath(fs::path("a") / "b" / "c").empty());
  TEST_ASSERT(ModelManager::IdFromRelativePath(fs::path("..") / "b").empty());
}

void TestModelDirComposition() {
  const TempBaseDir temp;
  const ModelManager manager(temp.path.string(), "model.sherpa.zipformer");
  TEST_ASSERT(manager.ModelDir("model.sherpa.zipformer") == temp.path / "sherpa" / "zipformer");
  TEST_ASSERT(manager.ModelDir("invalid id").empty());
  TEST_ASSERT(manager.GetBaseDir() == temp.path.string());
  TEST_ASSERT(manager.GetModelId() == "model.sherpa.zipformer");
}

void TestEnsureModelsAndGetModelInfoSuccess() {
  const TempBaseDir temp;
  const std::string id = CreateValidModel(temp.path, "sherpa", "zipformer");

  const ModelManager manager(temp.path.string(), id);
  const auto ensure = manager.EnsureModels();
  TEST_ASSERT(ensure.has_value());

  auto info = manager.GetModelInfo();
  TEST_ASSERT(info.has_value());
  TEST_ASSERT(info->backend == "sherpa-offline");
  TEST_ASSERT(info->runtime == "offline");
  TEST_ASSERT(info->family == "transducer");
  TEST_ASSERT(info->model_type == "transducer");
  TEST_ASSERT(info->language == "zh");
  TEST_ASSERT(info->supports_hotwords);
  TEST_ASSERT(!info->supports_token_timestamps);
  TEST_ASSERT(info->size_bytes == 42);
  TEST_ASSERT(info->rejected_files.empty());
  TEST_ASSERT(info->File("tokens") == (temp.path / "sherpa" / "zipformer" / "tokens.txt").string());
  TEST_ASSERT(info->File("encoder") ==
              (temp.path / "sherpa" / "zipformer" / "encoder.onnx").string());

  // Monadic chaining over the Expected result.
  auto family_upper = manager.GetModelInfo().transform([](const ModelInfo& m) {
    std::string family = m.family;
    for (auto& c : family) {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return family;
  });
  TEST_ASSERT(family_upper.has_value());
  TEST_ASSERT(*family_upper == "TRANSDUCER");
}

void TestEnsureModelsMissingMetadata() {
  const TempBaseDir temp;
  const ModelManager manager(temp.path.string(), "model.sherpa.missing");

  const auto ensure = manager.EnsureModels();
  TEST_ASSERT(!ensure.has_value());
  TEST_ASSERT(ensure.error().find("vinput-model.json") != std::string::npos);

  const auto info = manager.GetModelInfo();
  TEST_ASSERT(!info.has_value());
  TEST_ASSERT(info.error().find("vinput-model.json") != std::string::npos);
}

void TestGetModelInfoInvalidJson() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "broken";
  fs::create_directories(dir);
  WriteFile(dir / "vinput-model.json", "{not valid json");

  const ModelManager manager(temp.path.string(), "model.sherpa.broken");
  const auto info = manager.GetModelInfo();
  TEST_ASSERT(!info.has_value());
  TEST_ASSERT(info.error().find("failed to parse") != std::string::npos);
}

void TestValidateRejectsPathEscape() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "escape";
  fs::create_directories(dir);
  WriteFile(dir / "tokens.txt", "<blk> 0\n");
  WriteFile(dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "model": {
    "tokens": "../../outside.txt",
    "transducer": {"encoder": "encoder.onnx"}
  }
})json");

  const ModelManager manager(temp.path.string(), "model.sherpa.escape");
  const auto result = manager.Validate("model.sherpa.escape");
  TEST_ASSERT(!result.has_value());
  TEST_ASSERT(result.error().find("out-of-bounds") != std::string::npos);
}

void TestValidateRejectsMissingAssets() {
  const TempBaseDir temp;

  // tokens.txt declared but absent on disk.
  const fs::path dir = temp.path / "sherpa" / "notokens";
  fs::create_directories(dir);
  WriteFile(dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "model": {
    "tokens": "tokens.txt",
    "transducer": {"encoder": "encoder.onnx"}
  }
})json");

  const ModelManager manager(temp.path.string(), "model.sherpa.notokens");
  const auto result = manager.Validate("model.sherpa.notokens");
  TEST_ASSERT(!result.has_value());
  TEST_ASSERT(result.error().find("tokens file not found") != std::string::npos);
}

void TestValidateRejectsMissingFamily() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "nofamily";
  fs::create_directories(dir);
  WriteFile(dir / "vinput-model.json", R"json({"backend": "sherpa-offline"})json");

  const ModelManager manager(temp.path.string(), "model.sherpa.nofamily");
  const auto result = manager.Validate("model.sherpa.nofamily");
  TEST_ASSERT(!result.has_value());
  TEST_ASSERT(result.error().find("family") != std::string::npos);
}

void TestValidateSuccess() {
  const TempBaseDir temp;
  const std::string id = CreateValidModel(temp.path, "sherpa", "zipformer");
  const ModelManager manager(temp.path.string());
  TEST_ASSERT(manager.Validate(id).has_value());
  TEST_ASSERT(!manager.Validate("model.sherpa.nonexistent").has_value());
  TEST_ASSERT(!manager.Validate("not-a-model-id").has_value());
}

void TestListModelsAndListDetailed() {
  const TempBaseDir temp;
  const std::string id_a = CreateValidModel(temp.path, "sherpa", "alpha");
  const std::string id_b = CreateValidModel(temp.path, "funasr", "beta");

  // A broken model: unparsable metadata must surface as ModelState::Broken.
  const fs::path broken_dir = temp.path / "sherpa" / "broken";
  fs::create_directories(broken_dir);
  WriteFile(broken_dir / "vinput-model.json", "{not valid json");

  const ModelManager manager(temp.path.string());
  const auto ids = manager.ListModels();
  TEST_ASSERT(ids.size() == 3);
  TEST_ASSERT(ids[0] == "model.funasr.beta");
  TEST_ASSERT(ids[1] == "model.sherpa.alpha");
  TEST_ASSERT(ids[2] == "model.sherpa.broken");

  const auto detailed = manager.ListDetailed(id_a);
  TEST_ASSERT(detailed.size() == 3);
  for (const auto& summary : detailed) {
    if (summary.id == id_a) {
      TEST_ASSERT(summary.state == ModelState::Active);
      TEST_ASSERT(summary.model_type == "transducer");
      TEST_ASSERT(summary.language == "zh");
      TEST_ASSERT(summary.supports_hotwords);
      TEST_ASSERT(!summary.supports_token_timestamps);
      TEST_ASSERT(summary.size_bytes == 42);
    } else if (summary.id == id_b) {
      TEST_ASSERT(summary.state == ModelState::Installed);
    } else {
      TEST_ASSERT(summary.state == ModelState::Broken);
    }
  }
}

void TestRemoveModel() {
  const TempBaseDir temp;
  const std::string id = CreateValidModel(temp.path, "sherpa", "zipformer");
  const fs::path model_dir = temp.path / "sherpa" / "zipformer";

  const ModelManager manager(temp.path.string());
  TEST_ASSERT(fs::exists(model_dir));
  TEST_ASSERT(manager.Remove(id).has_value());
  TEST_ASSERT(!fs::exists(model_dir));

  // Removing again must fail: directory no longer exists.
  const auto again = manager.Remove(id);
  TEST_ASSERT(!again.has_value());
  TEST_ASSERT(again.error().find("does not exist") != std::string::npos);

  // Invalid ids are rejected before touching the filesystem.
  TEST_ASSERT(!manager.Remove("not-a-model-id").has_value());
  TEST_ASSERT(!manager.Remove("model.a..b").has_value());
}

void TestRemoveRejectsBaseDirEscape() {
  const TempBaseDir temp;
  const ModelManager manager(temp.path.string());

  // An id whose canonical path would resolve outside the base dir is rejected
  // by the id grammar itself (path separators are forbidden in model ids).
  const auto result = manager.Remove("model....evil");
  TEST_ASSERT(!result.has_value());
  TEST_ASSERT(result.error().find("invalid model id") != std::string::npos);
}

void TestSupportsTokenTimestampsMetadata() {
  const TempBaseDir temp;

  const fs::path timed_dir = temp.path / "sherpa" / "timed";
  fs::create_directories(timed_dir);
  WriteFile(timed_dir / "tokens.txt", "<blk> 0\n");
  WriteFile(timed_dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(timed_dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "language": "zh",
  "supports_hotwords": false,
  "supports_token_timestamps": true,
  "size_bytes": 128,
  "model": {
    "tokens": "tokens.txt",
    "transducer": {"encoder": "encoder.onnx"}
  }
})json");

  const fs::path bad_type_dir = temp.path / "sherpa" / "badts";
  fs::create_directories(bad_type_dir);
  WriteFile(bad_type_dir / "tokens.txt", "<blk> 0\n");
  WriteFile(bad_type_dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(bad_type_dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "supports_token_timestamps": "yes",
  "model": {
    "tokens": "tokens.txt",
    "transducer": {"encoder": "encoder.onnx"}
  }
})json");

  const ModelManager timed_mgr(temp.path.string(), "model.sherpa.timed");
  const auto info = timed_mgr.GetModelInfo();
  TEST_ASSERT(info.has_value());
  TEST_ASSERT(info->supports_token_timestamps);

  const ModelManager manager(temp.path.string(), "model.sherpa.badts");
  TEST_ASSERT(manager.Validate(manager.GetModelId()).has_value());
  const auto bad_info = manager.GetModelInfo();
  TEST_ASSERT(bad_info.has_value());
  TEST_ASSERT(!bad_info->supports_token_timestamps);

  const auto detailed = manager.ListDetailed(manager.GetModelId());
  TEST_ASSERT(detailed.size() == 2);
  for (const auto& summary : detailed) {
    if (summary.id == "model.sherpa.timed") {
      TEST_ASSERT(summary.state == ModelState::Installed);
      TEST_ASSERT(summary.supports_token_timestamps);
    } else {
      TEST_ASSERT(summary.id == manager.GetModelId());
      TEST_ASSERT(summary.state == ModelState::Active);
      TEST_ASSERT(!summary.supports_token_timestamps);
    }
  }

  RemoteModelEntry remote_default;
  remote_default.vinput_model = glz::json_t(glz::json_t::object_t{});
  TEST_ASSERT(!remote_default.supports_token_timestamps());

  RemoteModelEntry remote_timed;
  remote_timed.vinput_model = glz::json_t(glz::json_t::object_t{
      {"supports_token_timestamps", true},
  });
  TEST_ASSERT(remote_timed.supports_token_timestamps());
}

void TestFunasrNanoAssetResolution() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "funasr-nano";
  fs::create_directories(dir / "tokenizer");
  WriteFile(dir / "encoder_adaptor.int8.onnx", "fake-adaptor");
  WriteFile(dir / "llm.int8.onnx", "fake-llm");
  WriteFile(dir / "embedding.int8.onnx", "fake-embedding");
  WriteFile(dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "funasr_nano",
  "language": "zh",
  "model": {
    "funasr_nano": {
      "encoder_adaptor": "encoder_adaptor.int8.onnx",
      "llm": "llm.int8.onnx",
      "embedding": "embedding.int8.onnx",
      "tokenizer": "tokenizer"
    }
  }
})json");

  const std::string id = "model.sherpa.funasr-nano";
  const ModelManager manager(temp.path.string(), id);
  TEST_ASSERT(manager.Validate(id).has_value());
  const auto info = manager.GetModelInfo();
  TEST_ASSERT(info.has_value());
  TEST_ASSERT(info->File("encoder_adaptor") == (dir / "encoder_adaptor.int8.onnx").string());
  TEST_ASSERT(info->File("encoder_adapter").empty());
  TEST_ASSERT(info->File("llm") == (dir / "llm.int8.onnx").string());
  TEST_ASSERT(info->File("embedding") == (dir / "embedding.int8.onnx").string());
  TEST_ASSERT(info->File("tokenizer") == (dir / "tokenizer").string());
}

void TestAndThenChainingAcrossOperations() {
  const TempBaseDir temp;
  const std::string id = CreateValidModel(temp.path, "sherpa", "zipformer");
  const ModelManager manager(temp.path.string(), id);

  // Chain EnsureModels -> GetModelInfo monadically.
  auto chained = manager.EnsureModels().and_then([&manager]() { return manager.GetModelInfo(); });
  TEST_ASSERT(chained.has_value());
  TEST_ASSERT(chained->family == "transducer");

  const ModelManager missing(temp.path.string(), "model.sherpa.absent");
  auto failed = missing.EnsureModels().and_then([&missing]() { return missing.GetModelInfo(); });
  TEST_ASSERT(!failed.has_value());
  TEST_ASSERT(failed.error().find("vinput-model.json") != std::string::npos);
}

void TestWhisperCppModelValidation() {
  const TempBaseDir temp;
  const fs::path model_dir = temp.path / "whispercpp" / "breeze-asr-25-q5k";
  fs::create_directories(model_dir);
  WriteFile(model_dir / "ggml-breeze-asr-25-q5_k.bin", "fake-ggml-weights");
  WriteFile(model_dir / "vinput-model.json",
            R"json({
  "backend": "whispercpp-offline",
  "runtime": "offline",
  "family": "whisper",
  "language": "zh",
  "supports_hotwords": false,
  "size_bytes": 1024,
  "model": {
    "num_threads": 4,
    "whisper": {
      "model": "ggml-breeze-asr-25-q5_k.bin",
      "language": "zh",
      "use_gpu": true
    }
  }
})json");

  const std::string id = "model.whispercpp.breeze-asr-25-q5k";
  const ModelManager manager(temp.path.string(), id);

  // Embedded vocabulary: must pass EnsureModels and Validate without tokens.txt.
  TEST_ASSERT(manager.EnsureModels().has_value());
  TEST_ASSERT(manager.Validate(id).has_value());

  const auto info = manager.GetModelInfo();
  TEST_ASSERT(info.has_value());
  TEST_ASSERT(info->backend == "whispercpp-offline");
  TEST_ASSERT(info->family == "whisper");
  TEST_ASSERT(info->File("model") == (model_dir / "ggml-breeze-asr-25-q5_k.bin").string());
  TEST_ASSERT(info->ParamBool("use_gpu", false));
  TEST_ASSERT(info->RuntimeLanguageHint() == "zh");

  // Missing weight file must still be rejected.
  fs::remove(model_dir / "ggml-breeze-asr-25-q5_k.bin");
  TEST_ASSERT(!manager.EnsureModels().has_value());
  TEST_ASSERT(!manager.Validate(id).has_value());
}

} // namespace

int main() {
  TestAsrSelection();
  TestBrokenModelSelection();
  TestModelIdPathMapping();
  TestModelDirComposition();
  TestEnsureModelsAndGetModelInfoSuccess();
  TestEnsureModelsMissingMetadata();
  TestGetModelInfoInvalidJson();
  TestValidateRejectsPathEscape();
  TestValidateRejectsMissingAssets();
  TestValidateRejectsMissingFamily();
  TestValidateSuccess();
  TestListModelsAndListDetailed();
  TestSupportsTokenTimestampsMetadata();
  TestFunasrNanoAssetResolution();
  TestRemoveModel();
  TestRemoveRejectsBaseDirEscape();
  TestAndThenChainingAcrossOperations();
  TestWhisperCppModelValidation();
  std::printf("All test_model_manager cases passed successfully.\n");
  return 0;
}
