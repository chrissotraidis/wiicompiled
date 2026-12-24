// Riivolution overlay loading (host-IO shim). See riivolution.h.
//
// Ported behavior from Dolphin Emulator's DiscIO/RiivolutionParser and
// RiivolutionPatcher (https://github.com/dolphin-emu/dolphin).
// Copyright 2021 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "hle/storage/riivolution.h"

#include "hle/riivolution_contract.h"
#include "hle/runtime_parse_helpers.h"
#include "memory.h"
#include "nand_path.h"
#include "recomp_mod_loader.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "runtime_product.h"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace {

struct RiivoState {
    std::vector<RuntimeRiivolution::Overlay> overlays;
    std::optional<RuntimeRiivolution::SaveRedirect> saveRedirect;
};

std::once_flag g_riivoOnce;
RiivoState g_riivoState;

bool RiivoXmlWithinDepthBudget(std::string_view xml, size_t maxDepth = 64) {
    size_t depth = 0;
    size_t i = 0;
    const size_t n = xml.size();
    while (i < n) {
        const size_t lt = xml.find('<', i);
        if (lt == std::string_view::npos) {
            break;
        }
        i = lt + 1;
        if (i >= n) {
            return false;
        }
        if (xml.compare(i, 3, "!--") == 0) {
            const size_t end = xml.find("-->", i + 3);
            if (end == std::string_view::npos) return false;
            i = end + 3;
            continue;
        }
        if (xml.compare(i, 8, "![CDATA[") == 0) {
            const size_t end = xml.find("]]>", i + 8);
            if (end == std::string_view::npos) return false;
            i = end + 3;
            continue;
        }
        if (xml[i] == '?' || xml[i] == '!') {
            const size_t end = xml.find('>', i + 1);
            if (end == std::string_view::npos) return false;
            i = end + 1;
            continue;
        }
        const bool closing = (xml[i] == '/');
        if (closing) {
            ++i;
        }
        char quote = '\0';
        size_t gt = std::string_view::npos;
        for (size_t j = i; j < n; ++j) {
            const char c = xml[j];
            if (quote != '\0') {
                if (c == quote) quote = '\0';
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '>') {
                gt = j;
                break;
            }
        }
        if (gt == std::string_view::npos) {
            return false;
        }
        if (closing) {
            if (depth > 0) --depth;
        } else {
            size_t tail = gt;
            while (tail > i && (xml[tail - 1] == ' ' || xml[tail - 1] == '\t' ||
                                xml[tail - 1] == '\r' || xml[tail - 1] == '\n')) {
                --tail;
            }
            const bool selfClosing = (tail > i && xml[tail - 1] == '/');
            if (!selfClosing) {
                ++depth;
                if (depth > maxDepth) {
                    return false;
                }
            }
        }
        i = gt + 1;
    }
    return true;
}

bool RiivoPatchExpansionWithinBudget(const RiivolutionContract::Disc& disc) {
    constexpr size_t kMaxActivePatchRefs = 2048;
    constexpr size_t kMaxParamValueBytes = 4096;
    constexpr size_t kMaxTotalExpandedBytes = 16u * 1024u * 1024u;
    size_t activeRefs = 0;
    size_t estimatedBytes = 0;

    auto estimateField = [&](const std::string& field, size_t maxParamLen) -> bool {
        size_t placeholders = 0;
        size_t pos = 0;
        while ((pos = field.find("{$", pos)) != std::string::npos) {
            ++placeholders;
            pos += 2;
        }
        const size_t growth = placeholders > 0 && maxParamLen > 0
            ? (placeholders > kMaxTotalExpandedBytes / maxParamLen
                   ? kMaxTotalExpandedBytes + 1
                   : placeholders * maxParamLen)
            : 0;
        if (field.size() > kMaxTotalExpandedBytes - estimatedBytes ||
            growth > kMaxTotalExpandedBytes - estimatedBytes - field.size()) {
            return false;
        }
        estimatedBytes += field.size() + growth;
        return true;
    };

    for (const auto& section : disc.sections) {
        for (const auto& option : section.options) {
            const uint32_t selected = option.selectedChoice;
            if (selected == 0 || selected > option.choices.size()) continue;
            const auto& choice = option.choices[selected - 1];
            for (const auto& ref : choice.patchReferences) {
                if (++activeRefs > kMaxActivePatchRefs) return false;
                size_t maxParamLen = 6;
                for (const auto& param : ref.params) {
                    if (param.second.size() > kMaxParamValueBytes) return false;
                    if (param.second.size() > maxParamLen) maxParamLen = param.second.size();
                }
                const auto patchIt = std::find_if(disc.patches.begin(), disc.patches.end(),
                    [&](const auto& candidate) { return candidate.id == ref.id; });
                if (patchIt == disc.patches.end()) continue;
                if (!estimateField(patchIt->root, maxParamLen)) return false;
                for (const auto& f : patchIt->filePatches) {
                    if (!estimateField(f.disc, maxParamLen) || !estimateField(f.external, maxParamLen)) return false;
                }
                for (const auto& d : patchIt->folderPatches) {
                    if (!estimateField(d.disc, maxParamLen) || !estimateField(d.external, maxParamLen)) return false;
                }
                for (const auto& s : patchIt->savegamePatches) {
                    if (!estimateField(s.external, maxParamLen)) return false;
                }
                for (const auto& m : patchIt->memoryPatches) {
                    if (!estimateField(m.valuefile, maxParamLen)) return false;
                }
            }
        }
    }
    return true;
}

std::optional<std::string> RiivoReadFile(const fs::path& path) {
    constexpr uintmax_t kMaxRiivoXmlBytes = 1024u * 1024u;
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec || fs::is_symlink(status) || !fs::is_regular_file(status)) {
        return std::nullopt;
    }
    const auto fileSize = fs::file_size(path, ec);
    if (ec || fileSize > kMaxRiivoXmlBytes) {
        return std::nullopt;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream.is_open()) {
        return std::nullopt;
    }
    std::string content(static_cast<size_t>(fileSize), '\0');
    if (fileSize > 0) {
        stream.read(content.data(), static_cast<std::streamsize>(fileSize));
        if (!stream) {
            return std::nullopt;
        }
    }
    return content;
}

// Six-character game ID ("RMCP01") from guest low memory, with the same RMCP
// fallback the rest of the storage HLE uses for boots that have not written
// the disc header yet.
std::string RiivoGameId() {
    const uint32_t code = RuntimeHle::CurrentGameCode(0x524D4350u); // "RMCP"
    std::string id(6, '\0');
    id[0] = static_cast<char>((code >> 24) & 0xffu);
    id[1] = static_cast<char>((code >> 16) & 0xffu);
    id[2] = static_cast<char>((code >> 8) & 0xffu);
    id[3] = static_cast<char>(code & 0xffu);

    uint16_t maker = 0;
    if (Memory::Contains(0x80000004u, 2u)) {
        maker = Memory::Read16(0x80000004u);
    }
    const char makerHi = static_cast<char>((maker >> 8) & 0xffu);
    const char makerLo = static_cast<char>(maker & 0xffu);
    if (std::isalnum(static_cast<unsigned char>(makerHi)) &&
        std::isalnum(static_cast<unsigned char>(makerLo))) {
        id[4] = makerHi;
        id[5] = makerLo;
    } else {
        id[4] = '0';
        id[5] = '1';
    }
    return id;
}

// Every narrow path string here is UTF-8, including the ones the XML halves of
// resolved paths are concatenated with.
using RuntimeConfigFile::PathFromUtf8;
using RuntimeConfigFile::PathToUtf8;

std::string RiivoGenericText(const fs::path& path) {
    const std::u8string text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

std::string RiivoComparablePath(const fs::path& path) {
    std::string text = RiivoGenericText(path.lexically_normal());
#ifdef _WIN32
    RuntimeHle::LowerInPlace(text);
#endif
    return text;
}

void RiivoAddRoot(std::vector<RuntimeRiivolution::Overlay>& overlays, fs::path root,
                  const char* source) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        RT_LOG(RT_TAG_RIIVOLUTION) << "rejected overlay root (" << (source ? source : "unknown")
                  << "): " << PathToUtf8(root) << " is not a reachable directory" << std::endl;
        return;
    }

    fs::path normalized = fs::weakly_canonical(root, ec);
    if (ec) {
        normalized = root.lexically_normal();
    }

    const std::string comparable = RiivoComparablePath(normalized);
    const auto duplicate =
        std::find_if(overlays.begin(), overlays.end(), [&](const RuntimeRiivolution::Overlay& overlay) {
            return RiivoComparablePath(overlay.root) == comparable;
        });
    if (duplicate != overlays.end()) {
        return;
    }

    RT_LOG(RT_TAG_RIIVOLUTION) << "overlay root (" << (source ? source : "unknown")
              << "): " << PathToUtf8(normalized) << std::endl;
    overlays.push_back({std::move(normalized), std::nullopt});
}

std::vector<RuntimeRiivolution::Overlay> RiivoDiscoverRoots() {
    std::vector<RuntimeRiivolution::Overlay> overlays;

    // Discovery order is precedence order: DVDInit applies the roots in
    // reverse, so an explicitly configured root (command line first, then
    // Config.toml) always outranks the mod manifest.
    for (const auto& root : RuntimeConfigFile::OverlayRoots()) {
        // A relative overlay root resolves against the config file that named
        // it, never against whatever working directory the process happened
        // to be started in.
        RiivoAddRoot(overlays, RuntimeNandPath::ResolveConfiguredPath(root),
                     "command line or Config.toml");
    }

    if (RuntimeProduct::IsRetroRewind()) {
        if (const char* modsDir = std::getenv("KARTPAD_RETRO_REWIND_MODS_DIR");
            modsDir != nullptr && modsDir[0] != '\0') {
            RiivoAddRoot(overlays, PathFromUtf8(modsDir), "Retro Rewind mods folder");
        }
    }

    // The one canonical Retro Rewind installation setup recorded. Only the
    // Retro Rewind product applies it: overlaying the base product with the
    // pack's menu archives made "base game" boot as a half-Retro-Rewind build.
    if (const auto retroRewindRoot =
            RuntimeProduct::IsRetroRewind() ? RuntimeConfigFile::RetroRewindRoot() : std::string{};
        !retroRewindRoot.empty()) {
        RiivoAddRoot(overlays, RuntimeNandPath::ResolveConfiguredPath(retroRewindRoot),
                     "canonical Retro Rewind installation");
    }

    for (const auto& root : RecompMod::DvdOverlayRoots()) {
        RiivoAddRoot(overlays, root, "recomp mod manifest");
    }

    return overlays;
}

// The Riivolution XMLs describing an overlay root, plus the SD-root directory
// that absolute external paths resolve against.
struct RiivoXmlSet {
    fs::path sdRoot;
    std::vector<fs::path> xmlFiles;
};

std::optional<RiivoXmlSet> RiivoFindXmls(const fs::path& overlayRoot) {
    std::error_code ec;

    // Distribution-pinned XML from recomp.yml: a path relative to the pack
    // folder. The pack folder sits inside the virtual SD root (e.g.
    // <sd>/RetroRewind6), so externals resolve against the root's parent.
    const std::string& configured = RecompMod::RiivolutionXml();
    if (!configured.empty()) {
        const fs::path configuredXml = overlayRoot / PathFromUtf8(configured);
        if (fs::is_regular_file(configuredXml, ec)) {
            return RiivoXmlSet{overlayRoot.parent_path(), {configuredXml}};
        }
    }

    // Dolphin-style discovery: the overlay root is itself a virtual SD root
    // carrying <root>/riivolution/*.xml.
    const fs::path xmlDirectory = overlayRoot / "riivolution";
    if (fs::is_directory(xmlDirectory, ec)) {
        std::vector<fs::path> xmlFiles;
        for (const auto& entry : fs::directory_iterator(xmlDirectory, ec)) {
            if (ec) {
                break;
            }
            if (entry.is_regular_file(ec) && entry.path().extension() == ".xml") {
                xmlFiles.push_back(entry.path());
            }
        }
        if (!xmlFiles.empty()) {
            // Sort so the same folder always produces the same disc.
            std::sort(xmlFiles.begin(), xmlFiles.end());
            return RiivoXmlSet{overlayRoot, std::move(xmlFiles)};
        }
    }

    return std::nullopt;
}

std::vector<RiivolutionContract::OptionSelection> RiivoManifestSelections() {
    std::vector<RiivolutionContract::OptionSelection> selections;
    for (const auto& selection : RecompMod::RiivolutionOptionSelections()) {
        selections.push_back({selection.section, selection.option, selection.choice});
    }
    return selections;
}

static bool RiivoPathWithinRoot(const fs::path& candidate, const fs::path& sdRoot) {
    std::error_code ec;
    const auto status = fs::symlink_status(candidate, ec);
    if (ec || fs::is_symlink(status)) {
        return false;
    }
    const fs::path canonicalRoot = fs::weakly_canonical(sdRoot, ec);
    if (ec) {
        return false;
    }
    const fs::path canonicalCandidate = fs::weakly_canonical(candidate, ec);
    if (ec) {
        return false;
    }
    const std::string rootText = RiivoComparablePath(canonicalRoot);
    const std::string candText = RiivoComparablePath(canonicalCandidate);
    if (candText == rootText) {
        return true;
    }
    const std::string prefix = (!rootText.empty() && rootText.back() == '/') ? rootText : (rootText + "/");
    return candText.size() >= prefix.size() && candText.compare(0, prefix.size(), prefix) == 0;
}

bool RiivoSavePathWithinRoot(const fs::path& candidate, const fs::path& sdRoot) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(candidate, ec);
    if (!ec && fs::is_symlink(st)) {
        return false;
    }
    // Walk ancestors up to sdRoot to reject intermediate symlinks strictly under sdRoot.
    for (fs::path cur = candidate.parent_path(); !cur.empty() && cur != cur.parent_path();
         cur = cur.parent_path()) {
        ec.clear();
        if (fs::equivalent(cur, sdRoot, ec) && !ec) {
            break;
        }
        ec.clear();
        const fs::file_status parentSt = fs::symlink_status(cur, ec);
        if (!ec && fs::is_symlink(parentSt)) {
            return false;
        }
    }
    ec.clear();
    const fs::path canonicalRoot = fs::weakly_canonical(sdRoot, ec);
    if (ec || canonicalRoot.empty()) {
        return false;
    }
    ec.clear();
    const fs::path canonicalCandidate = fs::weakly_canonical(candidate, ec);
    if (ec || canonicalCandidate.empty()) {
        return false;
    }
    std::string rootText = RiivoGenericText(canonicalRoot);
    while (rootText.size() > 1 && rootText.back() == '/') {
        rootText.pop_back();
    }
    const std::string candText = RiivoGenericText(canonicalCandidate);
    const std::string prefix = rootText == "/" ? rootText : (rootText + "/");
    return candText.size() > prefix.size() && candText.compare(0, prefix.size(), prefix) == 0;
}

void RiivoCollectMappings(const RiivolutionContract::Patch& patch, const std::string& sdRootGeneric,
                          const std::string& xmlDirGeneric, RuntimeRiivolution::PatchSet& set) {
    const std::string patchRoot =
        RiivolutionContract::ResolvePatchRoot(sdRootGeneric, xmlDirGeneric, patch.root);
    const fs::path sdRootPath = PathFromUtf8(sdRootGeneric);
    std::error_code ec;

    // Dolphin applies each patch's file patches first, then its folder
    // patches; with last-registration-wins that means folders shadow files
    // within one patch, and later patches shadow earlier ones.
    for (const auto& file : patch.filePatches) {
        if (file.disc.empty()) {
            ++set.skippedExternals;
            continue;
        }
        const auto resolved =
            RiivolutionContract::MakeAbsoluteFromRelative(sdRootGeneric, patchRoot, file.external);
        if (!resolved) {
            ++set.skippedExternals;
            continue;
        }
        const fs::path hostFile = PathFromUtf8(*resolved);
        if (!RiivoPathWithinRoot(hostFile, sdRootPath) || !fs::is_regular_file(hostFile, ec)) {
            ++set.skippedExternals;
            continue;
        }
        set.mappings.push_back(
            {RuntimeRiivolution::Mapping::Kind::File, file.disc, hostFile, true, file.create});
    }

    for (const auto& folder : patch.folderPatches) {
        const auto resolved =
            RiivolutionContract::MakeAbsoluteFromRelative(sdRootGeneric, patchRoot, folder.external);
        if (!resolved) {
            ++set.skippedExternals;
            continue;
        }
        const fs::path hostFolder = PathFromUtf8(*resolved);
        if (!RiivoPathWithinRoot(hostFolder, sdRootPath) || !fs::is_directory(hostFolder, ec)) {
            ++set.skippedExternals;
            continue;
        }
        const auto kind = folder.disc.empty() ? RuntimeRiivolution::Mapping::Kind::FolderByName
                                              : RuntimeRiivolution::Mapping::Kind::Folder;
        set.mappings.push_back({kind, folder.disc, hostFolder, folder.recursive, folder.create});
    }
}

std::optional<RuntimeRiivolution::PatchSet> RiivoLoadPatchSet(const fs::path& overlayRoot,
                                                              RiivoState& state) {
    const auto xmlSet = RiivoFindXmls(overlayRoot);
    if (!xmlSet) {
        return std::nullopt;
    }

    const std::string gameId = RiivoGameId();
    const std::string sdRootGeneric = RiivoGenericText(xmlSet->sdRoot);
    const auto manifestSelections = RiivoManifestSelections();

    // Dolphin-compatible remembered choices; a recomp.yml pin overrides them.
    std::optional<RiivolutionContract::Config> config;
    const fs::path configXml =
        xmlSet->sdRoot / "riivolution" / "config" / (gameId.substr(0, 4) + ".xml");
    if (const auto configText = RiivoReadFile(configXml)) {
        if (RiivoXmlWithinDepthBudget(*configText)) {
            config = RiivolutionContract::ParseConfigString(*configText);
        } else {
            RT_LOG(RT_TAG_RIIVOLUTION) << "WARNING: " << PathToUtf8(configXml)
                      << " exceeds XML nesting depth budget; ignoring it" << std::endl;
        }
    }

    RuntimeRiivolution::PatchSet set;
    for (const fs::path& xmlFile : xmlSet->xmlFiles) {
        const auto text = RiivoReadFile(xmlFile);
        if (!text) {
            RT_LOG(RT_TAG_RIIVOLUTION) << "WARNING: cannot read " << PathToUtf8(xmlFile)
                      << std::endl;
            continue;
        }
        if (!RiivoXmlWithinDepthBudget(*text)) {
            RT_LOG(RT_TAG_RIIVOLUTION) << "WARNING: " << PathToUtf8(xmlFile)
                      << " exceeds XML nesting depth budget; ignoring it" << std::endl;
            continue;
        }

        auto disc = RiivolutionContract::ParseString(*text);
        if (!disc) {
            RT_LOG(RT_TAG_RIIVOLUTION) << "WARNING: " << PathToUtf8(xmlFile)
                      << " is not a valid Riivolution XML (version 1 wiidisc); ignoring it"
                      << std::endl;
            continue;
        }
        if (!disc->IsValidForGame(gameId, std::nullopt, std::nullopt)) {
            RT_LOG(RT_TAG_RIIVOLUTION) << PathToUtf8(xmlFile) << ": not valid for " << gameId
                      << ", skipped" << std::endl;
            continue;
        }

        if (config) {
            RiivolutionContract::ApplyConfigDefaults(*disc, *config);
        }
        RiivolutionContract::ApplySelections(*disc, manifestSelections);
        if (!RiivoPatchExpansionWithinBudget(*disc)) {
            RT_LOG(RT_TAG_RIIVOLUTION) << "WARNING: " << PathToUtf8(xmlFile)
                      << " exceeds patch expansion budget; ignoring it" << std::endl;
            continue;
        }

        const auto activePatches = disc->GeneratePatches(gameId);
        const std::string xmlDirGeneric = RiivoGenericText(xmlFile.parent_path());

        const size_t before = set.mappings.size();
        for (const auto& patch : activePatches) {
            RiivoCollectMappings(patch, sdRootGeneric, xmlDirGeneric, set);
        }

        // Highest-priority overlay with a <savegame> wins.
        if (!state.saveRedirect) {
            if (const auto* savegame = RiivolutionContract::FindSavegamePatch(activePatches)) {
                if (const auto resolvedSave = RiivolutionContract::MakeAbsoluteFromRelative(
                        sdRootGeneric, xmlDirGeneric, savegame->external)) {
                    const fs::path saveHostDir = PathFromUtf8(*resolvedSave);
                    if (!RiivoSavePathWithinRoot(saveHostDir, xmlSet->sdRoot)) {
                        RT_LOG(RT_TAG_RIIVOLUTION) << "WARNING: rejecting unsafe savegame redirect outside SD root: "
                                                   << PathToUtf8(saveHostDir) << std::endl;
                    } else {
                        state.saveRedirect =
                            RuntimeRiivolution::SaveRedirect{saveHostDir, savegame->clone};
                        RT_LOG(RT_TAG_RIIVOLUTION) << "savegame redirect: "
                                  << PathToUtf8(state.saveRedirect->hostDirectory)
                                  << (savegame->clone ? " (clone)" : "") << std::endl;
                    }
                }
            }
        }

        // A pack whose XML parses but activates nothing is the most confusing
        // failure this layer has: the game boots, plays, and quietly shows
        // vanilla content. Always say what happened.
        RT_LOG(RT_TAG_RIIVOLUTION) << PathToUtf8(xmlFile) << ": " << activePatches.size()
                  << " active patch(es), " << (set.mappings.size() - before) << " mapping(s)"
                  << std::endl;
        if (activePatches.empty()) {
            RT_LOG(RT_TAG_RIIVOLUTION) << "WARNING: " << PathToUtf8(xmlFile)
                      << " has no enabled options for " << gameId
                      << "; check the riivolution option selections (recomp.yml) or "
                      << sdRootGeneric << "/riivolution/config/" << gameId.substr(0, 4) << ".xml"
                      << std::endl;
        }
    }

    if (set.skippedExternals != 0) {
        RT_LOG(RT_TAG_RIIVOLUTION) << PathToUtf8(overlayRoot) << ": skipped "
                  << set.skippedExternals << " mapping(s) whose external path does not exist"
                  << std::endl;
    }

    return set;
}

void RiivoInitialize() {
    g_riivoState.overlays = RiivoDiscoverRoots();
    for (auto& overlay : g_riivoState.overlays) {
        overlay.patches = RiivoLoadPatchSet(overlay.root, g_riivoState);
    }
}

} // namespace

namespace RuntimeRiivolution {

const std::vector<Overlay>& Overlays() {
    std::call_once(g_riivoOnce, RiivoInitialize);
    return g_riivoState.overlays;
}

const std::optional<SaveRedirect>& GetSaveRedirect() {
    std::call_once(g_riivoOnce, RiivoInitialize);
    return g_riivoState.saveRedirect;
}

} // namespace RuntimeRiivolution
