#include "patch/PatchInstaller.h"

#include "common/PathText.h"
#include "common/ProgressThrottle.h"
#include "verifier/Sha256.h"

#include <algorithm>
#include <map>

namespace modlist::patch {
namespace fs = std::filesystem;

std::string RecoveryHeader(const fs::path& root) {
  return "Modlist patch recovery v1\nPENDING\nRoot: " + PathToUtf8(root) +
      "\nMOVE rows describe planned operations, which may not all have run.\n"
      "For file-by-file backups, restore original directories before their children.\n"
      "Original entries are in originals/. Do not restore if this record ends with COMMITTED.\n";
}

namespace {
const fs::path originals = fs::path(kWorkFolder) / L"originals";
const fs::path payload = fs::path(kWorkFolder) / L"new";

std::string EntryId(const PatchEntry& entry) {
  return std::to_string(entry.volume) + ":" + std::to_string(entry.id);
}

struct RestoreMove {
  fs::path source;
  PatchChild target;
};

using Plan = std::vector<RestoreMove>;
using CheckedPlan = Result<Plan>;

CheckedPlan InspectPlan(PatchFolder& folder, std::string_view record, const PatchOptions& options, fs::path& problem) {
  const auto header = RecoveryHeader(folder.Root());
  if (!record.starts_with(header) || !record.ends_with('\n') || record.find('\0') != record.npos ||
      !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, record.data(), static_cast<int>(record.size()), nullptr, 0)) {
    return CheckedPlan::Error("Unrecognized, incomplete or mismatched recovery journal");
  }
  record.remove_prefix(header.size());
  if (record.ends_with("COMMITTED\n")) return CheckedPlan::Error("COMMITTED");
  if (record.ends_with("RESTORED\n")) return CheckedPlan::Error("RESTORED");

  Plan pending;
  std::set<fs::path, PathLess> slots, targets;
  std::map<fs::path, size_t, PathLess> directories;
  while (!record.empty()) {
    if (options.cancelRequested && options.cancelRequested->load()) return CheckedPlan::Error("Recovery cancelled");
    const auto end = record.find('\n');
    const auto line = record.substr(0, end);
    record.remove_prefix(end + 1);
    if (line.starts_with("MKDIR\t") && IsPatchPathAllowed(PathFromUtf8(line.substr(6)))) {
      // No identity was recorded for a planned mkdir. Never delete a live directory based on it.
      continue;
    }
    const auto first = line.find('\t', 5);
    const auto last = line.rfind('\t');
    if (!line.starts_with("MOVE\t") || first == line.npos || first >= last || slots.size() >= 1000000) {
      return CheckedPlan::Error("Invalid recovery operation");
    }
    const auto source = PathFromUtf8(line.substr(5, first - 5)).make_preferred();
    const auto target = PathFromUtf8(line.substr(first + 1, last - first - 1)).make_preferred();
    const auto id = line.substr(last + 1);
    if (IsPatchPathAllowed(target) && source == payload / target) {
      // v1 journals record intent, not completion. Never take a published file away from the user.
      const auto staged = folder.Inspect(source);
      if (!staged.ok() || !staged.value() || staged.value()->directory || EntryId(*staged.value()) != id) {
        problem = target;
        return CheckedPlan::Error("Cannot rule out a partially published patch: " + PathToUtf8(target));
      }
      continue;
    }
    const auto slot = target.filename().wstring();
    if (!IsPatchPathAllowed(source) || target.parent_path() != originals || slot.empty() || slot.front() == L'0' ||
        slot.find_first_not_of(L"0123456789") != slot.npos ||
        !slots.insert(target).second || !targets.insert(source).second) {
      return CheckedPlan::Error("Unsafe or duplicate recovery entry");
    }
    const auto saved = folder.Inspect(target);
    const auto live = folder.Inspect(source);
    if (!saved.ok() || !live.ok() || saved.value().has_value() == live.value().has_value()) {
      problem = source;
      return CheckedPlan::Error("Missing or conflicting original: " + PathToUtf8(source));
    }
    const auto& entry = saved.value() ? *saved.value() : *live.value();
    if (!entry.id || EntryId(entry) != id) {
      problem = source;
      return CheckedPlan::Error("Original identity changed: " + PathToUtf8(source));
    }
    if (!saved.value()) continue; // Already restored, or never moved.
    if (entry.directory) directories.emplace(source, pending.size());
    pending.push_back({target, {source, entry}});
  }
  const auto contents = folder.List(originals);
  if (!contents.ok() || contents.value().size() != pending.size()) {
    return CheckedPlan::Error("Unexpected contents in the originals folder");
  }
  std::vector<PatchChild> markers;
  for (const auto& move : pending) {
    const auto parent = move.target.name.parent_path();
    if (parent.empty()) {
      markers.push_back(move.target);
    } else if (const auto it = directories.find(parent); it != directories.end()) {
      // File-by-file fallback moved each empty parent after its children.
      const auto& savedParent = pending[it->second].source;
      const auto nested = folder.Inspect(savedParent / move.target.name.filename());
      if (!nested.ok() || nested.value()) return CheckedPlan::Error("Backup directory has a conflicting child");
    } else {
      const auto live = folder.Inspect(parent);
      if (!live.ok() || !live.value() || !live.value()->directory) return CheckedPlan::Error("Missing original parent");
    }
  }
  if (auto layout = folder.CheckRecoveryLayout(markers); !layout.ok()) return CheckedPlan::Error(layout.error());
  std::sort(pending.begin(), pending.end(), [](const auto& a, const auto& b) {
    return a.target.name.native().size() < b.target.name.native().size();
  });
  return CheckedPlan::Ok(std::move(pending));
}
}  // namespace

PatchOutcome RecoverPatch(PatchFolder& folder, std::string_view confirmedDigest, const PatchOptions& options) {
  PatchOutcome result;
  result.recoveryFolder = folder.Root() / kWorkFolder;
  const auto cancelled = [&] { return options.cancelRequested && options.cancelRequested->load(); };
  const auto notify = [&](int percent, PatchProgress status) {
    if (options.progress) {
      try { options.progress(percent, status); } catch (...) {}
    }
  };
  notify(0, {PatchStage::RecoveryCheck});
  auto journal = folder.OpenRecoveryRecord();
  if (!journal.ok()) {
    result.detail = journal.error();
    return result;
  }
  struct Release {
    PatchFolder& folder;
    ~Release() { folder.CloseRecoveryRecord(); }
  } release{folder};
  const auto plan = InspectPlan(folder, journal.value(), options, result.problemPath);
  if (!plan.ok() || cancelled()) {
    result.cancelled = cancelled();
    result.detail = result.cancelled ? "Recovery cancelled" : plan.error();
    return result;
  }
  // The journal describes intent. Bind confirmation to the workspace and the moves still pending, too.
  const auto workspace = folder.Inspect(kWorkFolder);
  if (!workspace.ok() || !workspace.value()) {
    result.detail = "Cannot confirm recovery folder identity";
    return result;
  }
  auto& snapshot = journal.value();
  snapshot.push_back('\0');
  snapshot += EntryId(*workspace.value());
  for (const auto& move : plan.value()) snapshot += "\n" + PathToUtf8(move.source.filename());
  const auto digest = Sha256::HexDigest(snapshot);
  if (confirmedDigest.empty()) {
    result.recoveryDigest = digest;
    result.detail = "Recovery plan checked: " + std::to_string(plan.value().size()) + " pending moves";
    return result;
  }
  if (digest != confirmedDigest) {
    result.detail = "Recovery plan changed since confirmation";
    return result;
  }
  ProgressThrottle throttle;
  size_t done = 0;
  for (const auto& move : plan.value()) {
    if (cancelled()) {
      result.cancelled = true;
      result.detail = "Recovery cancelled";
      return result;
    }
    const auto restored = folder.Rename(move.source, move.target.entry, move.target.name);
    if (!restored.ok()) {
      result.problemPath = move.target.name;
      result.detail = "Cannot restore " + PathToUtf8(move.target.name) + ": " + restored.error();
      return result;
    }
    ++done;
    if (throttle.ShouldReport(done == plan.value().size())) {
      notify(static_cast<int>(99 * done / plan.value().size()), {PatchStage::Restoring, done, plan.value().size()});
    }
  }
  // Keep all staging data and the journal. Recovery never invokes recursive workspace cleanup.
  const auto remaining = folder.List(originals);
  if (!remaining.ok() || !remaining.value().empty() || !folder.CheckLayout().ok()) {
    result.detail = "Unable to confirm recovery";
    return result;
  }
  const auto retained = folder.RetainRecoveryFolder();
  if (!retained.ok()) {
    result.detail = retained.error();
    return result;
  }
  result.succeeded = true;
  result.originalsRestored = true;
  result.recoveryFolder.clear();
  result.retainedFolder = retained.value();
  result.detail = "Originals restored; workspace retained at " + PathToUtf8(retained.value());
  return result;
}

}  // namespace modlist::patch
