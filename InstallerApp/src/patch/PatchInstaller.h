#pragma once

#include "paths/PatchFolder.h"

#include <atomic>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace modlist::patch {

enum class PatchMode { Automatic, Manual };

enum class PatchStage {
  Checking, Saving, Extracting, Planning, Replacing, Finishing, Restoring,
  ManualCheck, Removing, RecoveryCheck, Complete
};

struct PatchProgress {
  PatchStage stage;
  size_t done = 0;
  size_t total = 0;
  int verified = 0;
  int extracted = 0;
  uint64_t bytesPerSecond = 0;
};

struct PatchOptions {
  const std::atomic_bool* cancelRequested = nullptr;
  std::function<void(int percent, const PatchProgress& status)> progress;
  // UTF-8 lines emitted serially; the view can queue them for its UI thread.
  std::function<void(std::string_view line)> log;
  // Detailed timings and identifiers intended for the saved log.
  std::function<void(std::string_view line)> diagnostics;
  PatchMode mode = PatchMode::Automatic;
};

struct PatchOutcome {
  bool succeeded = false;
  bool cancelled = false;
  std::string detail;
  std::filesystem::path recoveryFolder;
  bool originalsRestored = false;
  std::filesystem::path problemPath;
  std::string recoveryDigest;
  std::filesystem::path retainedFolder;
};

using PatchExtract = std::function<Result<void>(const std::filesystem::path& output)>;

PatchOutcome ApplyPatchTransaction(PatchFolder& folder,
    std::span<const std::filesystem::path> deletions, const PatchExtract& extract,
    const PatchOptions& options = {});

PatchOutcome ApplyPatch(PatchFolder& folder, const PatchOptions& options = {});
std::string RecoveryHeader(const std::filesystem::path& root);

// An empty digest only inspects the journal. Restore requires the preview's digest.
PatchOutcome RecoverPatch(PatchFolder& folder, std::string_view confirmedDigest = {},
                          const PatchOptions& options = {});

}  // namespace modlist::patch
