#include "manifest/Manifest.h"

#include "manifest/Json.h"
#include "common/PathText.h"
#include "verifier/Sha256.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

namespace modlist {

namespace {

Result<void> RequireObject(const JsonValue* value, const std::string& name) {
  if (value == nullptr || !value->IsObject()) {
    return Result<void>::Error("Manifest field '" + name + "' must be an object");
  }
  return Result<void>::Ok();
}

Result<void> RequireString(const JsonValue* value, const std::string& name) {
  if (value == nullptr || !value->IsString() || value->AsString().empty()) {
    return Result<void>::Error("Manifest field '" + name + "' must be a non-empty string");
  }
  return Result<void>::Ok();
}

bool IsHexSha256(const std::string& value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) {
           return std::isxdigit(c) != 0;
         });
}

std::string NormalizePathForCheck(std::filesystem::path path) {
  return GenericPathToUtf8(path);
}

std::string NormalizeManifestPath(std::filesystem::path path) {
  std::string text = GenericPathToUtf8(path);
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return text;
}

bool ManifestContainsFile(const std::vector<ManifestFile>& files, const std::filesystem::path& path) {
  const std::string expected = NormalizeManifestPath(path);
  return std::any_of(files.begin(), files.end(), [&](const ManifestFile& file) {
    return NormalizeManifestPath(file.path) == expected;
  });
}

Result<ManifestFile> ParseFile(const JsonValue& json, size_t index) {
  if (!json.IsObject()) {
    return Result<ManifestFile>::Error("Manifest file entry " + std::to_string(index) + " must be an object");
  }
  const JsonValue* path = json.Find("path");
  const JsonValue* size = json.Find("size");
  const JsonValue* hash = json.Find("sha256");
  if (auto required = RequireString(path, "files[].path"); !required.ok()) {
    return Result<ManifestFile>::Error(required.error());
  }
  if (size == nullptr || !size->IsNumber() || size->AsNumber(-1) < 0) {
    return Result<ManifestFile>::Error("Manifest field 'files[].size' must be a non-negative number");
  }
  if (auto required = RequireString(hash, "files[].sha256"); !required.ok()) {
    return Result<ManifestFile>::Error(required.error());
  }

  ManifestFile file;
  file.path = PathFromUtf8(path->AsString());
  file.size = static_cast<uint64_t>(size->AsNumber());
  file.sha256 = hash->AsString();
  std::transform(file.sha256.begin(), file.sha256.end(), file.sha256.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });

  if (!IsSafeManifestRelativePath(file.path)) {
    return Result<ManifestFile>::Error("Manifest file path is unsafe: " + NormalizePathForCheck(file.path));
  }
  if (!IsHexSha256(file.sha256)) {
    return Result<ManifestFile>::Error("Manifest SHA256 must be 64 hexadecimal characters: " + NormalizePathForCheck(file.path));
  }
  return Result<ManifestFile>::Ok(std::move(file));
}

Result<uint64_t> ParsePackerChunkSize(const JsonValue& root) {
  const JsonValue* hash = root.Find("hash");
  if (auto required = RequireObject(hash, "hash"); !required.ok()) {
    return Result<uint64_t>::Error(required.error());
  }
  const JsonValue* algorithm = hash->Find("algorithm");
  if (auto required = RequireString(algorithm, "hash.algorithm"); !required.ok()) {
    return Result<uint64_t>::Error(required.error());
  }
  std::string normalizedAlgorithm = algorithm->AsString();
  std::transform(normalizedAlgorithm.begin(), normalizedAlgorithm.end(),
                 normalizedAlgorithm.begin(), [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  if (normalizedAlgorithm != "sha256") {
    return Result<uint64_t>::Error("Manifest hash algorithm must be sha256");
  }
  const JsonValue* chunkSize = hash->Find("chunk_size");
  if (chunkSize == nullptr || !chunkSize->IsNumber()) {
    return Result<uint64_t>::Error("Manifest hash chunk_size must be a positive number");
  }
  const double value = chunkSize->AsNumber();
  const auto parsed = static_cast<uint64_t>(value);
  if (value <= 0 || static_cast<double>(parsed) != value) {
    return Result<uint64_t>::Error("Manifest hash chunk_size must be a positive integer");
  }
  return Result<uint64_t>::Ok(parsed);
}

Result<void> ParsePackerChunks(const JsonValue& json,
                               size_t fileIndex,
                               uint64_t chunkSize,
                               ManifestFile& file) {
  const JsonValue* chunks = json.Find("chunks");
  if (chunks == nullptr || !chunks->IsArray()) {
    return Result<void>::Error("Manifest field 'files[].chunks' must be an array");
  }
  const uint64_t expectedCount =
      file.size / chunkSize + (file.size % chunkSize == 0 ? 0 : 1);
  if (chunks->AsArray().size() != expectedCount) {
    return Result<void>::Error(
        "Manifest chunk count mismatch for file entry " + std::to_string(fileIndex));
  }
  file.chunkSha256.reserve(chunks->AsArray().size());
  for (const auto& value : chunks->AsArray()) {
    if (!value.IsString() || !IsHexSha256(value.AsString())) {
      return Result<void>::Error(
          "Manifest chunk SHA256 must be 64 hexadecimal characters for file entry " +
          std::to_string(fileIndex));
    }
    auto chunkHash = value.AsString();
    std::transform(chunkHash.begin(), chunkHash.end(), chunkHash.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    file.chunkSha256.push_back(std::move(chunkHash));
  }
  return Result<void>::Ok();
}

bool EndsWithInsensitive(std::string value, const std::string& suffix) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value.size() >= suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsArchiveBase(const std::filesystem::path& path) {
  const auto name = PathToUtf8(path.filename());
  return EndsWithInsensitive(name, ".7z") || EndsWithInsensitive(name, ".zip");
}

struct SplitArchiveVolume {
  std::filesystem::path base;
  std::string suffix;
};

std::optional<SplitArchiveVolume> SplitVolumePath(const std::filesystem::path& path) {
  auto suffix = PathToUtf8(path.extension());
  if (suffix.size() < 2) return std::nullopt;
  suffix.erase(0, 1);
  if (!std::all_of(suffix.begin(), suffix.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) {
    return std::nullopt;
  }
  auto base = path;
  base.replace_extension();
  if (!IsArchiveBase(base)) return std::nullopt;
  return SplitArchiveVolume{std::move(base), std::move(suffix)};
}

std::optional<size_t> VolumeNumber(std::string_view suffix) {
  size_t number = 0;
  const auto end = suffix.data() + suffix.size();
  const auto parsed = std::from_chars(suffix.data(), end, number);
  if (parsed.ec != std::errc{} || parsed.ptr != end || number == 0) return std::nullopt;
  return number;
}

int CompareArchiveBases(const std::filesystem::path& left, const std::filesystem::path& right) {
#ifdef _WIN32
  const auto a = left.generic_wstring();
  const auto b = right.generic_wstring();
  return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                              static_cast<int>(b.size()), TRUE) - CSTR_EQUAL;
#else
  return left.compare(right);
#endif
}

std::string InferArchiveName(const std::filesystem::path& firstArchivePart) {
  const auto split = SplitVolumePath(firstArchivePart);
  std::string name = PathToUtf8((split ? split->base : firstArchivePart).filename());
  if (EndsWithInsensitive(name, ".001")) {
    name.resize(name.size() - 4);
  }
  if (EndsWithInsensitive(name, ".7z")) {
    name.resize(name.size() - 3);
  } else if (EndsWithInsensitive(name, ".zip")) {
    name.resize(name.size() - 4);
  }
  return name;
}

Result<std::string> ReadArchiveName(const JsonValue& root,
                                    const std::filesystem::path& firstArchivePart) {
  std::string name;
  if (const JsonValue* value = root.Find("archive_name"); value != nullptr) {
    if (auto required = RequireString(value, "archive_name"); !required.ok()) {
      return Result<std::string>::Error(required.error());
    }
    name = value->AsString();
  } else {
    name = InferArchiveName(firstArchivePart);
  }

  if (!IsSafeArchiveFolderName(name)) {
    return Result<std::string>::Error(
        "Manifest field 'archive_name' is not a safe Windows folder name");
  }
  return Result<std::string>::Ok(std::move(name));
}

Result<std::filesystem::path> SelectFirstArchivePart(const std::vector<ManifestFile>& files) {
  using Selection = Result<std::filesystem::path>;
  // Only chunked packages infer their input. Never guess which of two copies is current.
  const auto less = [](const auto& a, const auto& b) { return CompareArchiveBases(a, b) < 0; };
  std::set<std::filesystem::path, decltype(less)> wholeNames(less);
  const ManifestFile* wholeArchive = nullptr;
  for (const auto& file : files) {
    if (IsArchiveBase(file.path)) {
      wholeNames.insert(file.path);
      if (!wholeArchive) wholeArchive = &file;
    }
  }
  const ManifestFile* firstVolume = nullptr;
  const ManifestFile* anyVolume = nullptr;
  for (const auto& file : files) {
    const auto split = SplitVolumePath(file.path);
    if (!split) continue;
    if (const auto whole = wholeNames.find(split->base); whole != wholeNames.end()) {
      return Selection::Error("Ambiguous archive: both " + GenericPathToUtf8(*whole) + " and " +
          GenericPathToUtf8(file.path) + " are listed. Keep only one archive set and regenerate the manifest.");
    }
    if (!firstVolume && VolumeNumber(split->suffix) == 1) firstVolume = &file;
    if (!anyVolume) anyVolume = &file;
  }
  if (firstVolume) return Selection::Ok(firstVolume->path);
  if (wholeArchive) return Selection::Ok(wholeArchive->path);
  if (anyVolume) return Selection::Ok(anyVolume->path);
  return Selection::Ok(files.front().path);
}

Result<Manifest> ParsePackerManifest(const JsonValue& root) {
  Manifest manifest;
  manifest.version = "modlist-manifest-chunks-v1";
  manifest.torrent.type = TorrentSourceType::TorrentFile;
  manifest.torrent.source = "package";

  auto chunkSize = ParsePackerChunkSize(root);
  if (!chunkSize.ok()) {
    return Result<Manifest>::Error(chunkSize.error());
  }
  manifest.hashChunkSize = chunkSize.value();

  if (const auto* paths = root.Find("delete_paths")) {
    if (!paths->IsArray()) return Result<Manifest>::Error("Manifest field 'delete_paths' must be an array");
    manifest.deletePaths.emplace();
    for (const auto& path : paths->AsArray()) {
      if (!path.IsString()) return Result<Manifest>::Error("Manifest 'delete_paths' entries must be strings");
      manifest.deletePaths->push_back(path.AsString());
    }
  }

  const JsonValue* files = root.Find("files");
  if (files == nullptr || !files->IsArray() || files->AsArray().empty()) {
    return Result<Manifest>::Error("Manifest field 'files' must be a non-empty array");
  }
  for (size_t i = 0; i < files->AsArray().size(); ++i) {
    auto file = ParseFile(files->AsArray()[i], i);
    if (!file.ok()) {
      return Result<Manifest>::Error(file.error());
    }
    if (auto chunks = ParsePackerChunks(
            files->AsArray()[i], i, manifest.hashChunkSize, file.value());
        !chunks.ok()) {
      return Result<Manifest>::Error(chunks.error());
    }
    manifest.files.push_back(std::move(file.value()));
  }

  if (const JsonValue* unpackedSize = root.Find("unpacked_size"); unpackedSize != nullptr) {
    if (!unpackedSize->IsNumber() || unpackedSize->AsNumber() < 0) {
      return Result<Manifest>::Error("Manifest field 'unpacked_size' must be a non-negative number");
    }
    manifest.unpackedSize = static_cast<uint64_t>(unpackedSize->AsNumber());
  }

  auto first = SelectFirstArchivePart(manifest.files);
  if (!first.ok()) return Result<Manifest>::Error(first.error());
  manifest.extract.firstArchivePart = std::move(first.value());
  if (manifest.extract.firstArchivePart.empty() || !IsSafeManifestRelativePath(manifest.extract.firstArchivePart)) {
    return Result<Manifest>::Error("Unable to infer a safe archive file from packer manifest");
  }
  if (const auto selection = SelectManifestArchive(manifest); !selection.ok()) {
    return Result<Manifest>::Error(selection.error());
  }
  auto archiveName = ReadArchiveName(root, manifest.extract.firstArchivePart);
  if (!archiveName.ok()) {
    return Result<Manifest>::Error(archiveName.error());
  }
  manifest.archiveName = std::move(archiveName.value());
  manifest.extract.targetSubfolder.clear();
  manifest.extract.cleanupAfterSuccess = false;
  manifest.extract.useSameDiskTemp = true;
  return Result<Manifest>::Ok(std::move(manifest));
}

}  // namespace

Result<ManifestArchive> SelectManifestArchive(const Manifest& manifest) {
  using Selection = Result<ManifestArchive>;
  const auto& firstPart = manifest.extract.firstArchivePart;
  if (firstPart.empty()) return Selection::Error("Manifest does not select an archive");
  auto split = SplitVolumePath(firstPart);
  if (!split) {
    const auto file = std::find_if(manifest.files.begin(), manifest.files.end(), [&](const auto& entry) {
      return entry.path == firstPart;
    });
    if (file == manifest.files.end()) return Selection::Error("Manifest does not list the archive file");
    return Selection::Ok({firstPart, {&*file}});
  }

  struct NumberedVolume {
    size_t number;
    std::string suffix;
    const ManifestFile* file;
  };
  std::vector<NumberedVolume> numbered;
  for (const auto& file : manifest.files) {
    auto volume = SplitVolumePath(file.path);
    if (!volume || CompareArchiveBases(split->base, volume->base) != 0) continue;
    const auto number = VolumeNumber(volume->suffix);
    if (!number) {
      return Selection::Error("Invalid archive volume number: " + GenericPathToUtf8(file.path));
    }
    numbered.push_back({*number, std::move(volume->suffix), &file});
  }
  if (numbered.empty()) return Selection::Error("Manifest does not list any archive volumes");
  std::sort(numbered.begin(), numbered.end(), [](const auto& left, const auto& right) {
    return left.number < right.number;
  });

  const auto width = numbered.front().number == 1 ? numbered.front().suffix.size() : split->suffix.size();
  ManifestArchive selection{std::move(split->base), {}};
  selection.volumes.reserve(numbered.size());
  for (size_t i = 0; i < numbered.size(); ++i) {
    const auto& [number, suffix, file] = numbered[i];
    if (i + 1 < numbered.size() && number == numbered[i + 1].number) {
      return Selection::Error("Duplicate archive volume number: " + GenericPathToUtf8(file->path));
    }
    if (number != i + 1) {
      auto missing = std::to_string(i + 1);
      if (missing.size() < width) missing.insert(0, width - missing.size(), '0');
      return Selection::Error("Missing archive volume in manifest: " + GenericPathToUtf8(selection.archivePath) +
                              '.' + missing);
    }
    if (suffix.size() < width || (suffix.size() > width && suffix.front() == '0')) {
      return Selection::Error("Invalid archive volume number: " + GenericPathToUtf8(file->path));
    }
    selection.volumes.push_back(file);
  }
  return Selection::Ok(std::move(selection));
}

Result<Manifest> ManifestLoader::LoadFromFile(const std::filesystem::path& path,
                                              std::string* manifestSha256) const {
  if (manifestSha256 != nullptr) manifestSha256->clear();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return Result<Manifest>::Error("Unable to open manifest: " + PathToUtf8(path));
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  const auto contents = std::move(buffer).str();
  auto result = LoadFromString(contents);
  if (result.ok() && manifestSha256 != nullptr) {
    try {
      *manifestSha256 = Sha256::HexDigest(contents);
    } catch (...) {
      // Identifying the package is optional and must not change loading.
    }
  }
  return result;
}

Result<Manifest> ManifestLoader::LoadFromString(const std::string& jsonText) const {
  try {
  auto parsed = ParseJson(jsonText);
  if (!parsed.ok()) {
    return Result<Manifest>::Error(parsed.error());
  }
  const JsonValue& root = parsed.value();
  if (!root.IsObject()) {
    return Result<Manifest>::Error("Manifest root must be an object");
  }

  if (const JsonValue* schema = root.Find("schema");
      schema != nullptr && schema->IsString() && schema->AsString() == "modlist-manifest-chunks-v1") {
    return ParsePackerManifest(root);
  }

  Manifest manifest;
  const JsonValue* version = root.Find("version");
  if (auto required = RequireString(version, "version"); !required.ok()) {
    return Result<Manifest>::Error(required.error());
  }
  manifest.version = version->AsString();

  const JsonValue* torrent = root.Find("torrent");
  if (auto required = RequireObject(torrent, "torrent"); !required.ok()) {
    return Result<Manifest>::Error(required.error());
  }
  const JsonValue* torrentType = torrent->Find("type");
  const JsonValue* torrentSource = torrent->Find("source");
  if (auto required = RequireString(torrentType, "torrent.type"); !required.ok()) {
    return Result<Manifest>::Error(required.error());
  }
  if (auto required = RequireString(torrentSource, "torrent.source"); !required.ok()) {
    return Result<Manifest>::Error(required.error());
  }
  if (torrentType->AsString() == "magnet") {
    manifest.torrent.type = TorrentSourceType::Magnet;
    if (torrentSource->AsString().find("magnet:?") != 0) {
      return Result<Manifest>::Error("Magnet source must start with magnet:?");
    }
  } else if (torrentType->AsString() == "torrent") {
    manifest.torrent.type = TorrentSourceType::TorrentFile;
  } else {
    return Result<Manifest>::Error("torrent.type must be 'magnet' or 'torrent'");
  }
  manifest.torrent.source = torrentSource->AsString();

  if (const JsonValue* trackers = root.Find("trackers"); trackers != nullptr) {
    if (auto required = RequireObject(trackers, "trackers"); !required.ok()) {
      return Result<Manifest>::Error(required.error());
    }
    if (const JsonValue* value = trackers->Find("use_online_tracker_list"); value != nullptr) {
      manifest.trackers.useOnlineTrackerList = value->AsBool(manifest.trackers.useOnlineTrackerList);
    }
    if (const JsonValue* value = trackers->Find("tracker_list_url"); value != nullptr && value->IsString()) {
      manifest.trackers.trackerListUrl = value->AsString();
    }
    if (const JsonValue* value = trackers->Find("continue_if_tracker_list_fails"); value != nullptr) {
      manifest.trackers.continueIfTrackerListFails = value->AsBool(manifest.trackers.continueIfTrackerListFails);
    }
  }

  if (const JsonValue* features = root.Find("torrent_features"); features != nullptr) {
    if (auto required = RequireObject(features, "torrent_features"); !required.ok()) {
      return Result<Manifest>::Error(required.error());
    }
    if (const JsonValue* value = features->Find("enable_dht"); value != nullptr) {
      manifest.torrentFeatures.enableDht = value->AsBool(manifest.torrentFeatures.enableDht);
    }
    if (const JsonValue* value = features->Find("enable_pex"); value != nullptr) {
      manifest.torrentFeatures.enablePex = value->AsBool(manifest.torrentFeatures.enablePex);
    }
    if (const JsonValue* value = features->Find("enable_lsd"); value != nullptr) {
      manifest.torrentFeatures.enableLsd = value->AsBool(manifest.torrentFeatures.enableLsd);
    }
  }

  if (const JsonValue* install = root.Find("install"); install != nullptr) {
    if (auto required = RequireObject(install, "install"); !required.ok()) {
      return Result<Manifest>::Error(required.error());
    }
    if (const JsonValue* value = install->Find("ask_user"); value != nullptr) {
      manifest.install.askUser = value->AsBool(manifest.install.askUser);
    }
    if (const JsonValue* value = install->Find("prefer_short_root_path"); value != nullptr) {
      manifest.install.preferShortRootPath = value->AsBool(manifest.install.preferShortRootPath);
    }
    if (const JsonValue* value = install->Find("example_path"); value != nullptr && value->IsString()) {
      manifest.install.examplePath = value->AsString();
    }
    if (const JsonValue* value = install->Find("max_recommended_path_length"); value != nullptr && value->IsNumber()) {
      manifest.install.maxRecommendedPathLength = static_cast<size_t>(value->AsNumber());
    }
    if (const JsonValue* value = install->Find("same_disk_temp_only"); value != nullptr) {
      manifest.install.sameDiskTempOnly = value->AsBool(manifest.install.sameDiskTempOnly);
    }
  }

  const JsonValue* files = root.Find("files");
  if (files == nullptr || !files->IsArray() || files->AsArray().empty()) {
    return Result<Manifest>::Error("Manifest field 'files' must be a non-empty array");
  }
  for (size_t i = 0; i < files->AsArray().size(); ++i) {
    auto file = ParseFile(files->AsArray()[i], i);
    if (!file.ok()) {
      return Result<Manifest>::Error(file.error());
    }
    manifest.files.push_back(std::move(file.value()));
  }

  if (const JsonValue* unpackedSize = root.Find("unpacked_size"); unpackedSize != nullptr) {
    if (!unpackedSize->IsNumber() || unpackedSize->AsNumber() < 0) {
      return Result<Manifest>::Error("Manifest field 'unpacked_size' must be a non-negative number");
    }
    manifest.unpackedSize = static_cast<uint64_t>(unpackedSize->AsNumber());
  }

  const JsonValue* extract = root.Find("extract");
  if (auto required = RequireObject(extract, "extract"); !required.ok()) {
    return Result<Manifest>::Error(required.error());
  }
  const JsonValue* firstArchivePart = extract->Find("first_archive_part");
  if (auto required = RequireString(firstArchivePart, "extract.first_archive_part"); !required.ok()) {
    return Result<Manifest>::Error(required.error());
  }
  manifest.extract.firstArchivePart = PathFromUtf8(firstArchivePart->AsString());
  if (!IsSafeManifestRelativePath(manifest.extract.firstArchivePart)) {
    return Result<Manifest>::Error("extract.first_archive_part is unsafe");
  }
  if (!ManifestContainsFile(manifest.files, manifest.extract.firstArchivePart)) {
    return Result<Manifest>::Error("extract.first_archive_part must match an entry in files[]");
  }
  if (const JsonValue* value = extract->Find("target_subfolder"); value != nullptr && value->IsString()) {
    manifest.extract.targetSubfolder = PathFromUtf8(value->AsString());
    if (!manifest.extract.targetSubfolder.empty() && !IsSafeManifestRelativePath(manifest.extract.targetSubfolder)) {
      return Result<Manifest>::Error("extract.target_subfolder is unsafe");
    }
  }
  if (const JsonValue* value = extract->Find("cleanup_after_success"); value != nullptr) {
    manifest.extract.cleanupAfterSuccess = value->AsBool(manifest.extract.cleanupAfterSuccess);
  }
  if (const JsonValue* value = extract->Find("use_same_disk_temp"); value != nullptr) {
    manifest.extract.useSameDiskTemp = value->AsBool(manifest.extract.useSameDiskTemp);
  }

  auto archiveName = ReadArchiveName(root, manifest.extract.firstArchivePart);
  if (!archiveName.ok()) {
    return Result<Manifest>::Error(archiveName.error());
  }
  manifest.archiveName = std::move(archiveName.value());

  return Result<Manifest>::Ok(std::move(manifest));
  } catch (const std::filesystem::filesystem_error&) {
    return Result<Manifest>::Error("Manifest paths must contain valid UTF-8 text");
  }
}

bool IsSafeManifestRelativePath(const std::filesystem::path& path) {
  if (path.empty() || path.is_absolute() || path.has_root_name() || path.has_root_directory()) {
    return false;
  }
  for (const auto& part : path) {
#ifdef _WIN32
    const std::wstring text = part.native();
    if (text == L".." || text == L"." || text.empty()) {
#else
    const std::string text = part.native();
    if (text == ".." || text == "." || text.empty()) {
#endif
      return false;
    }
  }
  return true;
}

bool IsSafeArchiveFolderName(const std::string& name) {
  if (name.empty() || name == "." || name == ".." ||
      name.back() == ' ' || name.back() == '.') {
    return false;
  }

  constexpr const char* invalid = "<>:\"/\\|?*";
  for (const unsigned char ch : name) {
    if (ch < 0x20 || std::strchr(invalid, static_cast<char>(ch)) != nullptr) {
      return false;
    }
  }

  std::string device = name.substr(0, name.find('.'));
  std::transform(device.begin(), device.end(), device.begin(), [](unsigned char ch) {
    return static_cast<char>(std::toupper(ch));
  });
  if (device == "CON" || device == "PRN" || device == "AUX" || device == "NUL") {
    return false;
  }
  if (device.size() == 4 &&
      (device.rfind("COM", 0) == 0 || device.rfind("LPT", 0) == 0) &&
      device[3] >= '1' && device[3] <= '9') {
    return false;
  }
  return true;
}

Result<std::filesystem::path> ResolveArchiveInstallFolder(
    const std::filesystem::path& selectedRoot,
    const std::string& archiveName) {
  if (selectedRoot.empty()) {
    return Result<std::filesystem::path>::Error("Install root folder is empty");
  }
  if (!IsSafeArchiveFolderName(archiveName)) {
    return Result<std::filesystem::path>::Error("Archive folder name is unsafe");
  }
  const std::u8string utf8Name(
      reinterpret_cast<const char8_t*>(archiveName.data()), archiveName.size());
  return Result<std::filesystem::path>::Ok(
      selectedRoot / std::filesystem::path(utf8Name));
}

}  // namespace modlist
