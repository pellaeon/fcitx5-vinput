#include <archive.h>
#include <archive_entry.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <stdexcept>

#include "common/asr/model_manager.h"
#include "common/config/core_config.h"
#include "common/registry/registry_cache.h"
#include "common/registry/registry_i18n.h"
#include "common/registry/registry_models.h"
#include "common/utils/path_utils.h"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {
void Require(bool ok, const std::string& message) {
  if (!ok)
    throw std::runtime_error(message);
}
void Write(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path) << text;
}
std::string Read(const fs::path& path) {
  std::ifstream input(path);
  return {std::istreambuf_iterator<char>(input), {}};
}
std::string Sha256(const std::string& text) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  Require(EVP_Digest(text.data(), text.size(), digest, &size, EVP_sha256(), nullptr) == 1,
          "cannot hash fixture");
  std::string result;
  for (unsigned int i = 0; i < size; ++i) {
    result += "0123456789abcdef"[digest[i] >> 4];
    result += "0123456789abcdef"[digest[i] & 15];
  }
  return result;
}
std::string Url(const fs::path& path) {
  return "file://" + path.string();
}
void WriteArchive(const fs::path& path) {
  auto* writer = archive_write_new();
  archive_write_set_format_pax_restricted(writer);
  Require(archive_write_open_filename(writer, path.c_str()) == ARCHIVE_OK, "open archive");
  for (const auto& name : {"encoder.onnx", "decoder.onnx", "tokens.txt"}) {
    auto* entry = archive_entry_new();
    archive_entry_set_pathname(entry, (std::string("package/") + name).c_str());
    archive_entry_set_size(entry, 4);
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    Require(archive_write_header(writer, entry) == ARCHIVE_OK, "archive header");
    Require(archive_write_data(writer, "test", 4) == 4, "archive data");
    archive_entry_free(entry);
  }
  Require(archive_write_close(writer) == ARCHIVE_OK, "close archive");
  archive_write_free(writer);
}

void Run(const fs::path& root) {
  setenv("XDG_CONFIG_HOME", (root / "config").c_str(), 1);
  setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1);
  setenv("XDG_DATA_HOME", (root / "data").c_str(), 1);
  ModelRepository repo((root / "models").string());
  std::string error;
  auto bundled = repo.FetchRegistry(std::vector<std::string>{}, &error);
  Require(error.empty() && !bundled.empty(), "bundled catalog unavailable: " + error);
  const auto& breeze = bundled.front();
  Require(breeze.short_id == "onnx-breeze25-zh-tw-int8-off" && breeze.files.size() == 3,
          "Breeze missing from selector catalog");
  Require(breeze.size_bytes == 1774982084 && breeze.vinput_model["family"] == "whisper",
          "Breeze size or runtime changed");
  uint64_t official_size = 0;
  for (const auto& file : breeze.files) {
    official_size += file.size_bytes;
    Require(file.urls.front().starts_with("https://huggingface.co/MediaTek-Research/") &&
                file.urls.front().find("a3a2256b20854a2009ca9b4e1d22a05aa7ba992e/") !=
                    std::string::npos,
            "Breeze must use pinned official downloads");
  }
  Require(official_size == breeze.size_bytes && !fs::exists(root / "models"),
          "listing models must not install weights");

  const std::string id = "model.sherpa-onnx.fixture";
  json manifest = {{"backend", "sherpa-offline"},
                   {"runtime", "offline"},
                   {"family", "whisper"},
                   {"language", "zh-TW"},
                   {"supports_hotwords", false},
                   {"model",
                    {{"tokens", "tokens.txt"},
                     {"whisper",
                      {{"encoder", "encoder.onnx"},
                       {"decoder", "decoder.onnx"},
                       {"language", "zh"},
                       {"task", "transcribe"}}}}}};
  json files = json::array();
  for (const auto& name : {"encoder.onnx", "decoder.onnx", "tokens.txt"}) {
    const std::string content = std::string("fixture ") + name;
    Write(root / "assets" / name, content);
    files.push_back({{"path", name},
                     {"urls", {Url(root / "missing"), Url(root / "assets" / name)}},
                     {"sha256", Sha256(content)},
                     {"size_bytes", content.size()}});
  }
  json item = {{"id", id}, {"short_id", "fixture"}, {"files", files}, {"vinput_model", manifest}};
  const auto registry = root / "registry.json";
  auto publish = [&](const json& entry) { Write(registry, json({{"items", {entry}}}).dump()); };
  publish(item);
  auto entries = repo.FetchRegistry(Url(registry), &error);
  Require(error.empty() && entries.size() == bundled.size() + 1 &&
              entries.front().short_id == "fixture",
          "remote catalog must be supplemented");
  std::vector<InstallProgress> progress;
  Require(repo.InstallModel(
              Url(registry), id, [&](const auto& value) { progress.push_back(value); }, &error),
          error);
  uint64_t total = 0;
  for (const auto& file : files)
    total += file["size_bytes"].get<uint64_t>();
  Require(!progress.empty() && progress.back().downloaded_bytes == total &&
              progress.back().total_bytes == total,
          "progress must cover all files");
  for (const auto& value : progress)
    Require(value.total_bytes == total && value.downloaded_bytes <= total, "invalid progress");
  ModelManager manager((root / "models").string(), id);
  Require(manager.Validate(id, &error), "installed model unavailable to selector: " + error);
  const auto info = manager.GetModelInfo(&error);
  Require(info.family == "whisper" && info.RuntimeLanguageHint() == "zh", "Whisper settings");
  Require(manager.ListDetailed(id).front().state == ModelState::Active, "model selection");
  const fs::path installed = manager.ModelDir(id);
  const std::string original = Read(installed / "decoder.onnx");
  auto failed_install = [&](const json& bad, const std::string& expected, bool before_download) {
    publish(bad);
    progress.clear();
    error.clear();
    Require(!repo.InstallModel(
                Url(registry), id, [&](const auto& value) { progress.push_back(value); }, &error),
            "invalid installation succeeded");
    Require(error.find(expected) != std::string::npos, "unexpected failure: " + error);
    Require(Read(installed / "decoder.onnx") == original, "failed install replaced old model");
    if (before_download)
      Require(progress.empty(), "invalid metadata caused a download");
    for (const auto& entry : fs::directory_iterator(root / "models"))
      Require(!entry.path().filename().string().starts_with(".tmp-"), "staging not cleaned");
  };
  json bad = item;
  bad["files"][1]["sha256"] = std::string(64, '0');
  failed_install(bad, "SHA256 mismatch", false);
  bad = item;
  bad["files"][1]["size_bytes"] = 1;
  failed_install(bad, "size mismatch", false);
  bad = item;
  bad["files"][1]["urls"] = {Url(root / "missing")};
  failed_install(bad, "failed to download", false);
  for (const auto& path : {"../escape", "/tmp/escape", "nested/../../escape", "./tokens.txt", ".",
                           "vinput-model.json", "nested\\escape"}) {
    bad = item;
    bad["files"][1]["path"] = path;
    failed_install(bad, "model", true);
  }
  bad = item;
  bad["files"][1]["path"] = "encoder.onnx";
  failed_install(bad, "invalid model file metadata", true);
  bad = item;
  bad["files"][1]["sha256"] = "";
  failed_install(bad, "invalid model file metadata", true);
  bad = item;
  bad["files"][1]["size_bytes"] = std::numeric_limits<uint64_t>::max();
  failed_install(bad, "invalid model file metadata", true);

  // Config-aware downloads use the same file staging and existing selection paths.
  CoreConfig config;
  config.registry.baseUrls.clear();
  publish(item);
  error.clear();
  Require(repo.InstallModel(config, {Url(registry)}, id, {}, &error), error);
  // Single archives retain checksum verification and top-level flattening.
  const fs::path archive = root / "fixture.tar";
  WriteArchive(archive);
  json archived = item;
  archived.erase("files");
  archived["urls"] = {Url(archive)};
  archived["sha256"] = Sha256(Read(archive));
  publish(archived);
  Require(repo.InstallModel(Url(registry), id, {}, &error), error);
  Require(Read(installed / "tokens.txt") == "test" && manager.Validate(id, &error),
          "archive installation regression");

  // A registry entry with the same ID takes precedence over the shipped supplement.
  json remote_breeze = {{"id", breeze.id}, {"short_id", "remote-breeze"}, {"files", files}};
  publish(remote_breeze);
  entries = repo.FetchRegistry(Url(registry), &error);
  Require(entries.size() == bundled.size() && entries.front().short_id == "remote-breeze",
          "duplicate model");
  fs::remove(vinput::registry::cache::ModelRegistryPath());
  entries = repo.FetchRegistry(config, {Url(root / "missing")}, &error);
  Require(error.empty() && entries.size() == bundled.size(),
          "bundled catalog must survive network failure");

  const std::string key = breeze.id + ".title";
  auto map = vinput::registry::LoadMergedCachedI18nMap("zh_TW", &error);
  Require(error.empty() && map.at(key).find("臺灣華語") != std::string::npos,
          "Traditional Chinese");
  map = vinput::registry::FetchMergedI18nMap(config, "en_US", &error);
  Require(map.at(key).find("Taiwanese Mandarin") != std::string::npos, "CLI title fallback");
  Write(vinput::registry::cache::I18nPath("en_US"), json({{key, "remote title"}}).dump());
  map = vinput::registry::LoadMergedCachedI18nMap("en_US", &error);
  Require(map.at(key) == "remote title", "remote title precedence");
  Write(vinput::path::VinputConfigDir() / "i18n.local.json", json({{key, "local title"}}).dump());
  map = vinput::registry::LoadMergedCachedI18nMap("en_US", &error);
  Require(map.at(key) == "local title", "local title override precedence");
}
} // namespace

int main() {
  std::string pattern = (fs::temp_directory_path() / "vinput-model-test-XXXXXX").string();
  char* created = mkdtemp(pattern.data());
  if (!created)
    return 1;
  const fs::path root(created);
  try {
    Run(root);
    fs::remove_all(root);
    std::cout << "model repository tests passed\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    fs::remove_all(root);
    return 1;
  }
}
