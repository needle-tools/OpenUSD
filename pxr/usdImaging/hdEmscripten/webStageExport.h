#ifndef HD_EMSCRIPTEN_WEB_STAGE_EXPORT_H
#define HD_EMSCRIPTEN_WEB_STAGE_EXPORT_H

#include "pxr/base/tf/stringUtils.h"
#include "pxr/usd/sdf/assetPath.h"
#include "pxr/usd/sdf/fileFormat.h"
#include "pxr/usd/sdf/layerUtils.h"
#include "pxr/usd/ar/packageUtils.h"
#include "pxr/usd/ar/resolver.h"
#include "pxr/usd/sdf/zipFile.h"
#include "pxr/usd/usd/stage.h"
#include "pxr/usd/usdShade/udimUtils.h"
#include "pxr/usd/usdUtils/assetLocalizationPackage.h"
#include "pxr/usd/usdUtils/dependencies.h"
#include "httpResolver/resolver.h"
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

using WebExportProgress = std::function<void(std::string const&, size_t, size_t)>;

// Reuse OpenUSD's localization and aligned ZIP writer, with a processing
// callback to remove unavailable references from the exported layer copies.
class WebUsdzPackage final : public UsdUtils_AssetLocalizationPackage {
public:
    explicit WebUsdzPackage(const std::unordered_map<std::string, std::string>& replacements)
        : _replacements(replacements) {}

    bool Write(const std::string& path) override {
        _writer = SdfZipFileWriter::CreateNew(path);
        return UsdUtils_AssetLocalizationPackage::Write(path) && _writer.Save();
    }

private:
    bool _WriteToPackage(const std::string& source, const std::string& destination) override {
        const auto resolved = ArGetResolver().Resolve(source);
        if (resolved.empty()) return false;
        const auto& path = resolved.GetPathString();
        const auto replacement = _replacements.find(path);
        const auto& file = replacement == _replacements.end() ? path : replacement->second;
        return !_writer.AddFile(file, destination).empty();
    }

    const std::unordered_map<std::string, std::string>& _replacements;
    SdfZipFileWriter _writer;
};

// Called on a pthread with the stage's resolver context bound. All USD work,
// including dirty layer export and localization, stays off the browser thread.
inline std::vector<std::string> WebExportStagePackage(UsdStageRefPtr const& stage,
    std::string const& directory, WebExportProgress const& progress,
    bool hasExportUrlModifier)
{
    namespace fs = std::filesystem;
    struct Mount { std::string directory, first; };
    std::map<std::string, Mount> mounts;
    fs::create_directories(directory);
    auto isPackage = [](std::string const& path) {
        return TfStringToLower(fs::path(path).extension().string()) == ".usdz";
    };
    std::function<std::string(std::string const&)> unpack;
    unpack = [&](std::string const& path) -> std::string {
        const bool nested = ArIsPackageRelativePath(path);
        if (!nested && !isPackage(path)) return path;
        auto const parts = nested ? ArSplitPackageRelativePathOuter(path)
                                  : std::make_pair(path, std::string());
        auto found = mounts.find(parts.first);
        if (found == mounts.end()) {
            SdfZipFile archive = SdfZipFile::Open(parts.first);
            if (!archive) throw std::runtime_error("Cannot read USD package");
            Mount mount{directory + "/package-" + std::to_string(mounts.size()), {}};
            for (auto file = archive.begin(); file != archive.end(); ++file) {
                const std::string name = *file;
                if (name.empty() || name.back() == '/') continue;
                fs::path relative(name);
                if (relative.is_absolute() || name.find('\\') != std::string::npos)
                    throw std::runtime_error("Unsafe USD package path");
                for (auto const& part : relative) if (part == "..")
                    throw std::runtime_error("Unsafe USD package path");
                auto const info = file.GetFileInfo();
                if (info.compressionMethod || info.encrypted)
                    throw std::runtime_error("USDZ members must be stored and unencrypted");
                if (mount.first.empty()) mount.first = name;
                const fs::path target = fs::path(mount.directory) / relative;
                fs::create_directories(target.parent_path());
                std::ofstream output(target, std::ios::binary);
                output.write(file.GetFile(), info.size);
                if (!output) throw std::runtime_error("Cannot extract USD package member");
            }
            if (mount.first.empty()) throw std::runtime_error("Empty USD package");
            found = mounts.emplace(parts.first, std::move(mount)).first;
        }
        return unpack(found->second.directory + "/" +
                      (nested ? parts.second : found->second.first));
    };

    progress("preparing", 0, 0);
    SdfLayerHandle root = stage->GetRootLayer();
    std::string source = root->GetRealPath();
    if (source.empty()) source = root->GetIdentifier();
    if (ArIsPackageRelativePath(source) || isPackage(source)) {
        source = unpack(source);
        // UsdUtils otherwise copies existing packages verbatim, dropping edits
        // in their inner layers. Overlay live authored layers on private copies.
        for (SdfLayerHandle const& layer : stage->GetUsedLayers(true)) {
            if (!ArIsPackageRelativePath(layer->GetRealPath())) continue;
            if (!layer->Export(unpack(layer->GetRealPath())))
                throw std::runtime_error("Cannot export authored USD layer");
        }
        if (!root->Export(source)) throw std::runtime_error("Cannot export package root");
    }

    progress("dependencies", 0, 0);
    std::vector<std::string> assets;
    auto& resolver = ArGetResolver();
    auto* httpResolver = dynamic_cast<HttpResolver*>(&ArGetUnderlyingResolver());
    const auto rootUrl = httpResolver ? httpResolver->GetUrlForResolvedPath(root->GetRealPath()) : std::string();
    const auto& stageUrl = rootUrl.empty() ? root->GetIdentifier() : rootUrl;
    const std::string exportId = hasExportUrlModifier || HasAssetUrlModifier() ? directory : std::string();
    std::unordered_map<std::string, std::string> remoteTiles;
    const SdfAssetPath sourcePath(source);
    // HTTP Resolve is lazy. It maps a URL to a cache path before anything has
    // checked whether that file exists, so the first pass finds tile candidates.
    const bool found = UsdUtilsComputeAllDependencies(sourcePath, nullptr, &assets, nullptr,
        [&](const SdfLayerHandle& layer, const UsdUtilsDependencyInfo& dependency) {
            if (httpResolver && UsdShadeUdimUtils::IsUdimIdentifier(dependency.GetAssetPath())) {
                for (const auto& tile : dependency.GetDependencies()) {
                    const auto path = resolver.Resolve(SdfComputeAssetPathRelativeToLayer(layer, tile));
                    if (path.empty() || fs::exists(path.GetPathString())) continue;
                    auto url = httpResolver->GetUrlForResolvedPath(path.GetPathString());
                    if (!url.empty()) remoteTiles.try_emplace(path.GetPathString(), std::move(url));
                }
            }
            return dependency;
        });
    if (!found) throw std::runtime_error("Cannot read the USD package root");
    auto missing = HttpResolverFindMissingAssets(remoteTiles, stageUrl, exportId);
    const HttpResolverMissingAssetsScope missingAssets(missing);
    std::unordered_map<std::string, std::string> replacements;
    size_t completed = 0;
    for (auto const& asset : assets) {
        auto const resolved = resolver.Resolve(asset);
        if (!resolved.empty()) {
            const auto& path = resolved.GetPathString();
            const auto url = httpResolver && !exportId.empty()
                ? httpResolver->GetUrlForResolvedPath(path) : std::string();
            if (!url.empty()) {
                // Materialize the selected source inside this export. The
                // stage's resolver cache retains its own source for this path.
                const auto output = directory + "/asset-" + std::to_string(completed);
                const auto file = httpResolver->FetchAndSaveAsset(url, output, stageUrl, exportId, path);
                if (file.empty()) missing.insert(path);
                else if (file != path) replacements.emplace(path, file.string());
            } else if (!resolver.OpenAsset(resolved)) {
                missing.insert(path);
            }
        }
        progress("dependencies", ++completed, assets.size());
    }

    std::set<std::string> omitted;
    WebUsdzPackage package(replacements);
    package.SetUserProcessingFunc([&](const SdfLayerHandle& layer, const UsdUtilsDependencyInfo& dependency) {
        // Keep usable UDIM or clip templates. Their discovered members are
        // localized by OpenUSD, and absent tile numbers are never warnings.
        const auto& path = dependency.GetAssetPath();
        if (path.empty() || !dependency.GetDependencies().empty() ||
            ArIsPackageRelativePath(layer->GetRealPath()) || layer->GetFileFormat()->IsPackage()) return dependency;

        const auto anchored = SdfComputeAssetPathRelativeToLayer(layer, path);
        const auto identifier = SdfLayer::SplitIdentifier(anchored).first;
        const auto resolved = resolver.Resolve(identifier);
        if (!resolved.empty() && (!UsdStage::IsSupportedFile(anchored) || SdfLayer::FindOrOpen(anchored)))
            return dependency;
        omitted.insert(path);
        return UsdUtilsDependencyInfo();
    });
    progress("packaging", 0, 0);
    if (!package.Build(sourcePath, std::string()) || !package.Write(directory + "/stage.usdz"))
        throw std::runtime_error("Could not package USD and its dependencies");
    return {omitted.begin(), omitted.end()};
}

PXR_NAMESPACE_CLOSE_SCOPE
#endif
