/*
    Stride Language Server Protocol (LSP) Server
    Provides real-time diagnostics, on-hover documentation, document symbols,
    go-to-definition, and completions for Stride language and domain files.
*/

#include <iostream>
#include <string>
#include <vector>
#include <map>
#include <sstream>
#include <fstream>
#include <memory>
#include <cctype>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <unordered_set>
#include <regex>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <fcntl.h>
#include <windows.h>
#ifdef ERROR
#undef ERROR
#endif
#else
#include <unistd.h>
#endif

#include "stride/parser/strideparser.h"
#include "stride/stridegen/codeanalysis.hpp"
#include "stride/stridegen/coderesolver.hpp"
#include "stride/stridegen/codevalidator.hpp"
#include "stride/utils/featureresolver.h"
#include "stride/stridegen/stridesystem.hpp"
#include "stride/parser/platformnode.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"
#include "stride/utils/astvalidation.h"
#include "stride/utils/logger.h"
#include "stride/utils/stridelibrary.h"

using namespace strd;

namespace {

// ============================================================================
// Simple JSON-RPC & JSON Builder Utilities
// ============================================================================

std::string escapeJson(const std::string &s) {
    std::ostringstream o;
    for (char c : s) {
        switch (c) {
            case '"': o << "\\\""; break;
            case '\\': o << "\\\\"; break;
            case '\b': o << "\\b"; break;
            case '\f': o << "\\f"; break;
            case '\n': o << "\\n"; break;
            case '\r': o << "\\r"; break;
            case '\t': o << "\\t"; break;
            default:
                if ('\x00' <= c && c <= '\x1f') {
                    o << "\\u" << std::hex << ((int)c);
                } else {
                    o << c;
                }
        }
    }
    return o.str();
}

static std::streambuf *g_realStdoutBuf = nullptr;

void sendLspResponse(const std::string &jsonPayload) {
    if (g_realStdoutBuf) {
        std::ostream realOut(g_realStdoutBuf);
        realOut << "Content-Length: " << jsonPayload.length() << "\r\n\r\n" << jsonPayload;
        realOut.flush();
    } else {
        std::cout << "Content-Length: " << jsonPayload.length() << "\r\n\r\n" << jsonPayload;
        std::cout.flush();
    }
}

std::string getTempFilePath() {
#ifdef _WIN32
    char tempPath[MAX_PATH];
    char tempFileName[MAX_PATH];
    if (GetTempPathA(MAX_PATH, tempPath) && GetTempFileNameA(tempPath, "strd", 0, tempFileName)) {
        return std::string(tempFileName);
    }
    return "stride_lsp_temp.stride";
#else
    char tempName[] = "/tmp/strd_lsp_XXXXXX";
    int fd = mkstemp(tempName);
    if (fd != -1) {
        close(fd);
        return std::string(tempName);
    }
    return "/tmp/stride_lsp_temp.stride";
#endif
}

std::string uriToPath(const std::string &uri) {
    std::string path = uri;
    const std::string prefix = "file:///";
    const std::string prefix2 = "file://";
    if (path.rfind(prefix, 0) == 0) {
        path = path.substr(prefix.length());
    } else if (path.rfind(prefix2, 0) == 0) {
        path = path.substr(prefix2.length());
    }
#ifdef _WIN32
    size_t pos = 0;
    while ((pos = path.find("%3A", pos)) != std::string::npos) {
        path.replace(pos, 3, ":");
        pos += 1;
    }
    while ((pos = path.find("%3a", pos)) != std::string::npos) {
        path.replace(pos, 3, ":");
        pos += 1;
    }
    for (char &c : path) {
        if (c == '/') c = '\\';
    }
#endif
    return path;
}

// ============================================================================
// Document Cache & Analysis State
// ============================================================================

struct DocumentState {
    std::string uri;
    std::string text;
    int version{0};
    ASTNode tree{nullptr};
    ASTNode importedTree{nullptr};
    std::map<std::string, ASTNode> importedByNs;
    std::vector<LangError> errors;
};

std::map<std::string, DocumentState> openDocuments;
extern std::string g_strideRoot;

// The platform a file inside <strideroot>/platforms/<P>/... belongs to, or "".
std::string platformFromPath(const std::string &docUri) {
    namespace fs = std::filesystem;
    if (g_strideRoot.empty()) return "";
    std::error_code ec;
    fs::path platformsDir = fs::weakly_canonical(fs::path(g_strideRoot) / "platforms", ec);
    if (ec) return "";
    fs::path absDir = fs::weakly_canonical(fs::path(uriToPath(docUri)).parent_path(), ec);
    if (ec) return "";
    fs::path rel = absDir.lexically_relative(platformsDir);
    if (rel.empty() || *rel.begin() == ".." || *rel.begin() == ".") return "";
    return rel.begin()->string();
}

// A hardware description file: one under strideroot/platforms, or one with no
// `use` of its own that declares hardware (a rig next to its program). The
// hardware resolver reads these together with the program that uses them; they
// are not compiled as programs.
bool isHardwareDescriptionFile(const std::string &docUri, ASTNode docTree) {
    if (!platformFromPath(docUri).empty()) return true;
    if (!docTree) return false;
    bool hasUse = false, declaresHardware = false;
    for (const auto &child : docTree->getChildren()) {
        if (!child) continue;
        if (child->getNodeType() == AST::Platform) hasUse = true;
        if (auto decl = std::dynamic_pointer_cast<DeclarationNode>(child)) {
            const std::string &t = decl->getEntityType();
            if (t == "hardwareBoard" || t == "device" || t == "platform" || t == "gpioPin") {
                declaresHardware = true;
            }
        }
    }
    return !hasUse && declaresHardware;
}

// The frameworks a document uses: its `use` lines. A program with none uses
// Desktop 1.0, as the compiler and the JIT assume, so its declarations
// (_DesktopFramework, its domains) are in scope.
std::vector<std::shared_ptr<SystemNode>> usedFrameworks(const std::string &docUri, ASTNode docTree) {
    std::vector<std::shared_ptr<SystemNode>> systems;
    if (!docTree) return systems;
    for (const auto &child : docTree->getChildren()) {
        if (child && child->getNodeType() == AST::Platform) {
            systems.push_back(std::static_pointer_cast<SystemNode>(child));
        }
    }
    if (systems.empty() && !isHardwareDescriptionFile(docUri, docTree)) {
        systems.push_back(std::make_shared<SystemNode>("Desktop", 1, 0, "", 0));
    }
    return systems;
}

ASTNode parseImportFile(const std::filesystem::path &file);

// The platformlib directory of the framework a `use` line selects. `use P` names
// a platform: <strideroot>/platforms/P/Platform.stride says which framework it
// runs (`framework: "STM32"` for STM32F7) and its frameworkVersion (1.0 if not
// given), as the compiler reads it. A `use` with no platform definition names
// the framework itself, at the version the line gives.
std::filesystem::path platformLibDir(const std::shared_ptr<SystemNode> &sys) {
    namespace fs = std::filesystem;
    std::string pName = sys->platformName();
    if (pName.empty() || g_strideRoot.empty()) return {};
    std::string framework = pName;
    std::string version = (sys->majorVersion() >= 0 && sys->minorVersion() >= 0)
        ? (std::to_string(sys->majorVersion()) + "." + std::to_string(sys->minorVersion()))
        : "1.0";
    std::error_code ec;
    fs::path platformFile = fs::path(g_strideRoot) / "platforms" / pName / "Platform.stride";
    if (fs::is_regular_file(platformFile, ec)) {
        if (ASTNode tree = parseImportFile(platformFile)) {
            for (const auto &child : tree->getChildren()) {
                auto decl = std::dynamic_pointer_cast<DeclarationNode>(child);
                if (!decl || decl->getEntityType() != "platform" || decl->getName() != pName) continue;
                auto fw = decl->getPropertyValue("framework");
                if (fw && fw->getNodeType() == AST::String) {
                    framework = std::static_pointer_cast<ValueNode>(fw)->getStringValue();
                    version = "1.0";
                    auto fwVer = decl->getPropertyValue("frameworkVersion");
                    if (fwVer && fwVer->getNodeType() == AST::String) {
                        version = std::static_pointer_cast<ValueNode>(fwVer)->getStringValue();
                    }
                }
                break;
            }
        }
    }
    return fs::path(g_strideRoot) / "frameworks" / framework / version / "platformlib";
}

// The platformlib directory of each framework the document uses.
std::vector<std::filesystem::path> getPlatformLibDirs(const std::string &docUri, ASTNode docTree) {
    std::vector<std::filesystem::path> dirs;
    if (g_strideRoot.empty()) return dirs;
    std::unordered_set<std::string> seen;
    for (const auto &sys : usedFrameworks(docUri, docTree)) {
        std::filesystem::path pDir = platformLibDir(sys);
        if (pDir.empty()) continue;
        std::string key = pDir.generic_string();
        if (seen.insert(key).second && std::filesystem::exists(pDir)) {
            dirs.push_back(pDir);
        }
    }
    return dirs;
}

// What a program file next to a hardware rig says about it: its `use P ... on X`
// lines and its imports. Parsed once per file version.
struct ProgramFileInfo {
    std::filesystem::file_time_type mtime;
    std::vector<std::pair<std::string, std::vector<std::string>>> uses; // platform, `on` names
    std::vector<std::string> imports;
};
std::map<std::string, ProgramFileInfo> g_programFileCache;

const ProgramFileInfo *programFileInfo(const std::filesystem::path &file) {
    std::error_code ec;
    auto mtime = std::filesystem::last_write_time(file, ec);
    if (ec) return nullptr;
    std::string key = file.generic_string();
    auto it = g_programFileCache.find(key);
    if (it != g_programFileCache.end() && it->second.mtime == mtime) return &it->second;

    ProgramFileInfo info;
    info.mtime = mtime;
    if (ASTNode tree = AST::parseFile(file.string().c_str(), file.string().c_str())) {
        for (const auto &child : tree->getChildren()) {
            if (!child) continue;
            if (child->getNodeType() == AST::Platform) {
                auto sys = std::static_pointer_cast<SystemNode>(child);
                info.uses.emplace_back(sys->platformName(), sys->hwPlatforms());
            } else if (child->getNodeType() == AST::Import) {
                info.imports.push_back(std::static_pointer_cast<ImportNode>(child)->importName());
            }
        }
    }
    return &(g_programFileCache[key] = std::move(info));
}

// The platforms of the programs that use this file as their hardware, the way the
// compiler gives a rig its platform. A rig has no `use` of its own: the program
// says `use AVR version 1.0 on BlinkRig`, the hardware resolver looks for
// BlinkRig.stride in the program's directory, and the rig's imports are read with
// the program's include paths (platforms/AVR/...). So look at the programs in this
// file's directory, as the compiler finds the rig there:
//  - one whose `use P ... on <Name>` names this file (its stem, package or a
//    hardwareBoard/device it declares) gives P;
//  - otherwise one that imports this file and uses a single platform gives that.
std::vector<std::string> platformsFromUsingPrograms(const std::string &docUri, ASTNode docTree) {
    namespace fs = std::filesystem;
    fs::path docPath = fs::path(uriToPath(docUri));
    std::unordered_set<std::string> names{docPath.stem().string()};
    if (docTree) {
        for (const auto &pkg : ASTQuery::getPackageNodes(docTree)) {
            const auto &segs = pkg->packageSegments();
            if (!segs.empty()) names.insert(segs.back());
        }
        for (const auto &child : docTree->getChildren()) {
            if (auto decl = std::dynamic_pointer_cast<DeclarationNode>(child)) {
                const std::string &t = decl->getEntityType();
                if (t == "hardwareBoard" || t == "device") names.insert(decl->getName());
            }
        }
    }

    std::vector<std::string> onMatches, importMatches;
    auto addUnique = [](std::vector<std::string> &v, const std::string &s) {
        if (!s.empty() && std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s);
    };
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(docPath.parent_path(), ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".stride") continue;
        if (fs::equivalent(entry.path(), docPath, ec)) continue;
        const ProgramFileInfo *info = programFileInfo(entry.path());
        if (!info || info->uses.empty()) continue;
        for (const auto &[platform, onNames] : info->uses) {
            for (const auto &on : onNames) {
                if (names.count(on)) addUnique(onMatches, platform);
            }
        }
        std::unordered_set<std::string> usedPlatforms;
        for (const auto &use : info->uses) usedPlatforms.insert(use.first);
        bool importsDoc = std::any_of(info->imports.begin(), info->imports.end(),
                                      [&](const std::string &n) { return names.count(n) > 0; });
        if (importsDoc && usedPlatforms.size() == 1) addUnique(importMatches, *usedPlatforms.begin());
    }
    return onMatches.empty() ? importMatches : onMatches;
}

// Directories an `import X` in this document is looked up in, in order. Mirrors the
// compiler (PlatformInitializer + StrideLibrary): the program's own directory, the
// platform's folders (resources, and boards/devices/cores in roots laid out before
// hardware/ existed), every hardware/<family>/{boards,devices,cores}, then the
// library. Nested imports use the same list. The platform comes from `use <P>`; for
// a file inside strideroot/platforms/<P>/..., from its location; and for a hardware
// rig with no `use`, from the programs that use it (platformsFromUsingPrograms).
// Extra import directories from the client (`stride.includePaths`), passed as -I
// like the compiler's. Searched right after the document's own directory.
std::vector<std::string> g_includePaths;

std::vector<std::filesystem::path> getImportSearchDirs(const std::string &docUri, ASTNode docTree) {
    namespace fs = std::filesystem;
    std::vector<fs::path> dirs;
    std::unordered_set<std::string> seen;
    auto add = [&](const fs::path &d) {
        std::error_code ec;
        if (d.empty() || !fs::is_directory(d, ec)) return;
        fs::path canon = fs::weakly_canonical(d, ec);
        std::string key = (ec ? d : canon).generic_string();
#ifdef _WIN32
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
#endif
        if (seen.insert(key).second) dirs.push_back(d);
    };

    fs::path currentDir = fs::path(uriToPath(docUri)).parent_path();
    add(currentDir);
    for (const auto &inc : g_includePaths) add(fs::path(inc));

    if (!g_strideRoot.empty()) {
        fs::path root(g_strideRoot);
        std::vector<std::string> platformNames;
        if (docTree) {
            for (const auto &child : docTree->getChildren()) {
                if (child && child->getNodeType() == AST::Platform) {
                    auto sys = std::static_pointer_cast<SystemNode>(child);
                    if (!sys->platformName().empty()) platformNames.push_back(sys->platformName());
                }
            }
        }
        std::string pathPlatform = platformFromPath(docUri);
        if (!pathPlatform.empty()) platformNames.push_back(pathPlatform);
        if (platformNames.empty()) {
            platformNames = platformsFromUsingPrograms(docUri, docTree);
        }
        for (const auto &p : platformNames) {
            fs::path pDir = root / "platforms" / p;
            for (const char *sub : {"boards", "devices", "cores", "resources"}) {
                add(pDir / sub);
            }
            add(pDir);
        }
        // Boards, devices and cores belong to no platform: they live in
        // hardware/<family>/, all searched (names are unique across families).
        std::error_code hwEc;
        std::vector<fs::path> families;
        for (const auto &entry : fs::directory_iterator(root / "hardware", hwEc)) {
            if (entry.is_directory(hwEc)) families.push_back(entry.path());
        }
        std::sort(families.begin(), families.end());
        for (const auto &family : families) {
            for (const char *sub : {"boards", "devices", "cores"}) {
                add(family / sub);
            }
        }
        add(root / "cores");
        add(root);
        add(root / "library" / "1.0");
    }
    for (const auto &pDir : getPlatformLibDirs(docUri, docTree)) {
        add(pDir);
    }
    // Last resort: every platform's hardware folders, for a hardware file no program
    // next to it uses yet (a new rig, or one whose program lives elsewhere). Board and
    // device names are unique across platforms, and the folders known to apply come first.
    if (!g_strideRoot.empty()) {
        std::error_code ec;
        fs::path platformsDir = fs::path(g_strideRoot) / "platforms";
        std::vector<fs::path> platformDirs;
        for (const auto &entry : fs::directory_iterator(platformsDir, ec)) {
            if (entry.is_directory(ec)) platformDirs.push_back(entry.path());
        }
        std::sort(platformDirs.begin(), platformDirs.end());
        for (const auto &pDir : platformDirs) {
            for (const char *sub : {"boards", "devices", "cores", "resources"}) {
                add(pDir / sub);
            }
        }
    }
    return dirs;
}

// Declarations from a `package X` file are reached both as `Name` and as `X::Name`
// (a rig says `overlays: ArduinoUno` and `pin: ArduinoUno::D2`). ASTQuery matches a
// namespace exactly, so the imported tree holds each such declaration twice: as
// parsed, and as a copy tagged with the package's namespace. Imported trees are
// cached for the session, so their copies are cached by node too.
std::map<std::string, std::vector<std::string>> g_filePackages; // parsed filename -> package
// Keyed by node address; the weak pointer tells a live node from a new one that
// reuses a freed address (imported trees are replaced when their file changes).
std::map<const AST *, std::pair<std::weak_ptr<AST>, ASTNode>> g_namespacedCopies;

void recordFilePackage(const std::string &filename, ASTNode fileTree) {
    if (!fileTree) return;
    auto packages = ASTQuery::getPackageNodes(fileTree);
    g_filePackages[filename] = packages.empty() ? std::vector<std::string>{}
                                                : packages[0]->packageSegments();
}

const std::vector<std::string> *packageOf(const ASTNode &decl) {
    if (!decl) return nullptr;
    auto it = g_filePackages.find(decl->getFilename());
    return (it == g_filePackages.end() || it->second.empty()) ? nullptr : &it->second;
}

// Adds `decl` to `tree`, plus its namespaced copy when it comes from a package.
void addImportedDeclaration(ASTNode tree, const ASTNode &decl) {
    tree->addChild(decl);
    const std::vector<std::string> *segs = packageOf(decl);
    if (!segs || decl->getCompilerProperty("namespaceTree")) return;
    auto it = g_namespacedCopies.find(decl.get());
    if (it == g_namespacedCopies.end() || it->second.first.lock() != decl) {
        ASTNode copy = decl->deepCopy();
        for (const auto &seg : *segs) {
            copy->appendToPropertyValue("namespaceTree",
                                        std::make_shared<ValueNode>(seg, __FILE__, __LINE__));
        }
        it = g_namespacedCopies.insert_or_assign(decl.get(), std::make_pair(std::weak_ptr<AST>(decl), copy)).first;
    }
    tree->addChild(it->second.second);
}

// Imported files, parsed once per version on disk: a file is parsed again when
// its modification time changes, so edits to an import show up without a restart.
struct ImportCacheEntry {
    std::filesystem::file_time_type mtime;
    ASTNode tree;
};
std::map<std::string, ImportCacheEntry> g_importCache;

ASTNode parseImportFile(const std::filesystem::path &file) {
    std::error_code ec;
    std::string key = std::filesystem::canonical(file, ec).string();
    if (ec) key = file.string();
    auto mtime = std::filesystem::last_write_time(file, ec);
    auto it = g_importCache.find(key);
    if (it != g_importCache.end() && !ec && it->second.mtime == mtime) return it->second.tree;

    ASTNode tree = AST::parseFile(file.string().c_str(), file.string().c_str());
    recordFilePackage(file.string(), tree);
    const bool replaced = it != g_importCache.end();
    if (tree) g_importCache[key] = {mtime, tree};
    else if (replaced) g_importCache.erase(it);
    if (replaced) {
        // Drop copies of nodes nothing holds any more (the old tree's, once the
        // documents that imported it have been analysed again).
        for (auto c = g_namespacedCopies.begin(); c != g_namespacedCopies.end();) {
            c = c->second.first.expired() ? g_namespacedCopies.erase(c) : std::next(c);
        }
    }
    return tree;
}

// Hardware layers (hardwareBoard, device) name an `overlays:` chain, and the
// hardware resolver puts the members of every layer's lists (ports, peripherals,
// pins, resources, ...) in scope, so a board can say `port: GPIOA` for a port its
// device family declares. Make those members visible by adding them to the
// imported tree. A name already declared at top level, or by a nearer layer, wins.
void addOverlayMembers(ASTNode docTree, ASTNode importedTree) {
    if (!docTree || !importedTree) return;
    std::map<std::string, std::shared_ptr<DeclarationNode>> layersByName;
    std::unordered_set<std::string> declared;
    auto indexTree = [&](ASTNode tree) {
        for (const auto &child : tree->getChildren()) {
            if (auto decl = std::dynamic_pointer_cast<DeclarationNode>(child)) {
                declared.insert(decl->getName());
                layersByName.emplace(decl->getName(), decl);
            }
        }
    };
    indexTree(docTree);
    indexTree(importedTree);

    auto overlayNames = [](const std::shared_ptr<DeclarationNode> &decl) {
        std::vector<std::string> names;
        ASTNode v = decl->getPropertyValue("overlays");
        if (!v) return names;
        std::vector<ASTNode> items = v->getNodeType() == AST::List ? v->getChildren() : std::vector<ASTNode>{v};
        for (const auto &item : items) {
            if (auto ent = std::dynamic_pointer_cast<EntityNode>(item)) names.push_back(ent->getName());
        }
        return names;
    };

    // A layer's own members are in scope too (a board's console names its own pins).
    std::vector<std::string> queue;
    for (const auto &child : docTree->getChildren()) {
        if (auto decl = std::dynamic_pointer_cast<DeclarationNode>(child)) {
            if (decl->getPropertyValue("overlays")) queue.push_back(decl->getName());
        }
    }
    std::unordered_set<std::string> visitedLayers;
    // Breadth-first, so nearer layers claim a member name before farther ones.
    for (size_t i = 0; i < queue.size(); ++i) {
        const std::string layerName = queue[i];
        if (!visitedLayers.insert(layerName).second) continue;
        auto it = layersByName.find(layerName);
        if (it == layersByName.end()) continue;
        for (const auto &prop : it->second->getProperties()) {
            ASTNode v = prop->getValue();
            if (!v || v->getNodeType() != AST::List) continue;
            for (const auto &item : v->getChildren()) {
                auto member = std::dynamic_pointer_cast<DeclarationNode>(item);
                if (member && declared.insert(member->getName()).second) {
                    addImportedDeclaration(importedTree, member);
                }
            }
        }
        for (const auto &n : overlayNames(it->second)) queue.push_back(n);
    }
}

// The file an import names, relative to a search directory: `import Control::Pid`
// is Control/Pid.stride, as the compiler's library finds it.
std::string importRelativePath(const std::shared_ptr<ImportNode> &imp) {
    std::string path = ASTQuery::getImportPath(imp);
    size_t pos = 0;
    while ((pos = path.find("::", pos)) != std::string::npos) {
        path.replace(pos, 2, "/");
        pos += 1;
    }
    return path;
}

void loadImportsForDocument(const std::string &docUri, ASTNode docTree, ASTNode importedTree,
                            std::map<std::string, ASTNode> *importedByNs = nullptr) {
    if (!docTree || !importedTree) return;
    if (importedByNs) importedByNs->clear();

    std::vector<std::filesystem::path> searchDirs = getImportSearchDirs(docUri, docTree);

    std::unordered_set<std::string> visited;
    std::vector<std::string> queue;
    std::map<std::string, std::vector<std::string>> directNsMap;

    // Board, device and resource files inside a platform are read together with
    // that platform's Platform.stride (which declares the platform itself), so make
    // it an implicit import. Platform.stride is found in the platform directory.
    if (!platformFromPath(docUri).empty() &&
        std::filesystem::path(uriToPath(docUri)).filename() != "Platform.stride") {
        queue.push_back("Platform");
    }

    for (const auto &child : docTree->getChildren()) {
        if (child->getNodeType() == AST::Import) {
            auto imp = std::static_pointer_cast<ImportNode>(child);
            std::string name = importRelativePath(imp);
            queue.push_back(name);
            directNsMap[name].push_back(imp->importName());
            if (!imp->importAlias().empty()) {
                directNsMap[name].push_back(imp->importAlias());
            }
        }
    }

    for (const auto &sys : usedFrameworks(docUri, docTree)) {
        std::filesystem::path pDir = platformLibDir(sys);
        if (!pDir.empty()) {
            for (const char *pf : {"Framework.stride", "Domains.stride"}) {
                std::filesystem::path fwFile = pDir / pf;
                if (std::filesystem::exists(fwFile) && std::filesystem::is_regular_file(fwFile)) {
                    ASTNode fwTree = parseImportFile(fwFile);
                    if (fwTree) {
                        for (const auto &fc : fwTree->getChildren()) {
                            if (fc->getNodeType() == AST::Declaration || fc->getNodeType() == AST::ArrayDeclaration) {
                                addImportedDeclaration(importedTree, fc);
                            } else if (fc->getNodeType() == AST::Import) {
                                auto subImp = std::static_pointer_cast<ImportNode>(fc);
                                if (!visited.count(importRelativePath(subImp))) {
                                    queue.push_back(importRelativePath(subImp));
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    while (!queue.empty()) {
        std::string impName = queue.back();
        queue.pop_back();

        if (visited.count(impName)) continue;
        visited.insert(impName);

        // As the compiler's library loads an import: in the first search directory
        // that has either, the file <path>.stride and the files of the directory
        // <path>/ whose names start with a capital (a package spread over a folder,
        // like Dsp::Filters).
        std::vector<std::filesystem::path> foundFiles;
        for (const auto &dir : searchDirs) {
            std::error_code ec;
            std::filesystem::path cand = dir / (impName + ".stride");
            std::filesystem::path candDir = dir / impName;
            bool fileExists = std::filesystem::is_regular_file(cand, ec);
            bool dirExists = std::filesystem::is_directory(candDir, ec);
            if (!fileExists && !dirExists) continue;
            if (fileExists) foundFiles.push_back(cand);
            if (dirExists) {
                std::vector<std::filesystem::path> dirFiles;
                for (const auto &entry : std::filesystem::directory_iterator(candDir, ec)) {
                    std::string stem = entry.path().stem().string();
                    if (entry.is_regular_file(ec) && entry.path().extension() == ".stride" &&
                        !stem.empty() && std::isupper(static_cast<unsigned char>(stem[0]))) {
                        dirFiles.push_back(entry.path());
                    }
                }
                std::sort(dirFiles.begin(), dirFiles.end());
                foundFiles.insert(foundFiles.end(), dirFiles.begin(), dirFiles.end());
            }
            break;
        }

        for (const auto &foundPath : foundFiles) {
            ASTNode impTree = parseImportFile(foundPath);

            if (impTree) {
                if (importedByNs && foundPath == foundFiles.front()) {
                    auto nsIt = directNsMap.find(impName);
                    if (nsIt != directNsMap.end()) {
                        for (const auto &ns : nsIt->second) {
                            (*importedByNs)[ns] = impTree;
                        }
                    }
                }
                for (const auto &child : impTree->getChildren()) {
                    if (child->getNodeType() == AST::Declaration || child->getNodeType() == AST::ArrayDeclaration) {
                        addImportedDeclaration(importedTree, child);
                    } else if (child->getNodeType() == AST::Import) {
                        auto subImp = std::static_pointer_cast<ImportNode>(child);
                        if (!visited.count(importRelativePath(subImp))) {
                            queue.push_back(importRelativePath(subImp));
                        }
                    }
                }
            }
        }
    }

    addOverlayMembers(docTree, importedTree);
}

std::string extractMetaDoc(ASTNode node) {
    if (!node) return "";
    auto decl = std::dynamic_pointer_cast<DeclarationNode>(node);
    if (!decl) return "";
    auto metaVal = decl->getPropertyValue("meta");
    if (metaVal) {
        auto valNode = std::dynamic_pointer_cast<ValueNode>(metaVal);
        if (valNode && valNode->getNodeType() == AST::String) {
            return valNode->getStringValue();
        }
    }
    return "";
}

struct TokenAtPosition {
    std::string token;
    bool followedByColon = false;
    bool precededByDot = false;
    bool followedByDot = false;
    std::string dotTargetEntity;
    bool precededByDoubleColon = false;
    bool followedByDoubleColon = false;
    std::string nsTargetEntity;
};

TokenAtPosition getTokenAtPosition(const std::string &content, int line, int character) {
    std::istringstream stream(content);
    std::string lineStr;
    int curLine = 0;
    while (std::getline(stream, lineStr)) {
        if (!lineStr.empty() && lineStr.back() == '\r') {
            lineStr.pop_back();
        }
        if (curLine == line) {
            if (character < 0 || character >= (int)lineStr.size()) {
                if (character == (int)lineStr.size() && !lineStr.empty()) {
                    character = (int)lineStr.size() - 1;
                } else {
                    return {};
                }
            }
            int start = character;
            while (start > 0 && (isalnum((unsigned char)lineStr[start - 1]) || lineStr[start - 1] == '_' || lineStr[start - 1] == '@')) {
                start--;
            }
            int end = character;
            while (end < (int)lineStr.size() && (isalnum((unsigned char)lineStr[end]) || lineStr[end] == '_' || lineStr[end] == '@')) {
                end++;
            }
            if (start < end) {
                TokenAtPosition res;
                res.token = lineStr.substr(start, end - start);
                int after = end;
                while (after < (int)lineStr.size() && (lineStr[after] == ' ' || lineStr[after] == '\t')) {
                    after++;
                }
                if (after + 1 < (int)lineStr.size() && lineStr[after] == ':' && lineStr[after + 1] == ':') {
                    res.followedByDoubleColon = true;
                } else if (after < (int)lineStr.size() && lineStr[after] == ':') {
                    res.followedByColon = true;
                }
                if (after < (int)lineStr.size() && lineStr[after] == '.') {
                    res.followedByDot = true;
                }
                int before = start - 1;
                while (before >= 0 && (lineStr[before] == ' ' || lineStr[before] == '\t')) {
                    before--;
                }
                if (before >= 1 && lineStr[before] == ':' && lineStr[before - 1] == ':') {
                    res.precededByDoubleColon = true;
                    int nsEnd = before - 1;
                    while (nsEnd > 0 && (lineStr[nsEnd - 1] == ' ' || lineStr[nsEnd - 1] == '\t')) {
                        nsEnd--;
                    }
                    int nsStart = nsEnd;
                    while (nsStart > 0 && (isalnum((unsigned char)lineStr[nsStart - 1]) || lineStr[nsStart - 1] == '_' || lineStr[nsStart - 1] == '@')) {
                        nsStart--;
                    }
                    if (nsStart < nsEnd) {
                        res.nsTargetEntity = lineStr.substr(nsStart, nsEnd - nsStart);
                    }
                } else if (before >= 0 && lineStr[before] == '.') {
                    res.precededByDot = true;
                    int entEnd = before;
                    while (entEnd > 0 && (lineStr[entEnd - 1] == ' ' || lineStr[entEnd - 1] == '\t')) {
                        entEnd--;
                    }
                    int entStart = entEnd;
                    while (entStart > 0 && (isalnum((unsigned char)lineStr[entStart - 1]) || lineStr[entStart - 1] == '_' || lineStr[entStart - 1] == '@')) {
                        entStart--;
                    }
                    if (entStart < entEnd) {
                        res.dotTargetEntity = lineStr.substr(entStart, entEnd - entStart);
                    }
                }
                return res;
            }
            return {};
        }
        curLine++;
    }
    return {};
}

std::string getWordAtPosition(const std::string &content, int line, int character) {
    return getTokenAtPosition(content, line, character).token;
}

extern ASTNode g_libraryRootTree;

ScopeStack buildScopeStackForPosition(ASTNode root, int targetLine, ASTNode importedTree = nullptr) {
    ScopeStack stack;
    if (!root) return stack;

    std::function<void(ASTNode)> traverse = [&](ASTNode node) {
        if (!node) return;
        auto decl = std::dynamic_pointer_cast<DeclarationNode>(node);
        if (decl) {
            std::string objType = decl->getEntityType();
            if (objType == "module" || objType == "reaction" || objType == "loop" ||
                objType == "_domainDefinition" || objType == "gameDefinition" ||
                objType == "domainDeclaration" || objType == "state") {
                
                std::vector<ASTNode> localBlocks = ASTQuery::getModuleEntities(decl);
                auto portsVal = decl->getPropertyValue("ports");
                if (portsVal) {
                    for (const auto &p : portsVal->getChildren()) {
                        localBlocks.push_back(p);
                    }
                }
                auto inputsVal = decl->getPropertyValue("inputs");
                if (inputsVal) {
                    for (const auto &inp : inputsVal->getChildren()) {
                        localBlocks.push_back(inp);
                    }
                }
                auto outputsVal = decl->getPropertyValue("outputs");
                if (outputsVal) {
                    for (const auto &outp : outputsVal->getChildren()) {
                        localBlocks.push_back(outp);
                    }
                }

                stack.push_back({ decl, localBlocks });
            }
        }

        for (const auto &child : node->getChildren()) {
            traverse(child);
        }
    };

    traverse(root);

    // A declaration whose schema marks a property providesScope (a functionTest's
    // target) uses the named declaration's entities and ports by name. Add them for
    // the top-level declaration that holds targetLine. The named declaration and the
    // schema usually come from the library or an import, so look there too.
    ASTNode lookupTree;
    for (const auto &child : root->getChildren()) {
        auto decl = std::dynamic_pointer_cast<DeclarationNode>(child);
        if (!decl) continue;
        if (decl->getLine() > targetLine ||
            (decl->getEndLine() >= 0 && decl->getEndLine() < targetLine)) {
            continue;
        }
        if (!lookupTree) {
            lookupTree = std::make_shared<AST>();
            for (ASTNode tree : {g_libraryRootTree, importedTree, root}) {
                if (!tree) continue;
                for (const auto &c : tree->getChildren()) lookupTree->addChild(c);
            }
        }
        try {
            for (const auto &provider : ASTQuery::getScopeProviders(decl, stack, lookupTree)) {
                stack.push_back({ provider, ASTQuery::getCallableMembers(provider) });
            }
        } catch (...) {
            // A half-typed declaration must not break hover or navigation
        }
    }
    return stack;
}

std::shared_ptr<DeclarationNode> findPortForBlockInScopeStack(const ScopeStack &scopeStack, ASTNode root, const std::string &blockName) {
    for (auto it = scopeStack.rbegin(); it != scopeStack.rend(); ++it) {
        for (const auto &node : it->second) {
            auto decl = std::dynamic_pointer_cast<DeclarationNode>(node);
            if (decl) {
                std::string type = decl->getEntityType();
                if (type.find("Port") != std::string::npos || type == "port") {
                    auto blockVal = decl->getPropertyValue("block");
                    if (!blockVal) blockVal = decl->getPropertyValue("entity");
                    if (blockVal) {
                        auto entNode = std::dynamic_pointer_cast<EntityNode>(blockVal);
                        if (entNode && entNode->getName() == blockName) return decl;
                        auto valNode = std::dynamic_pointer_cast<ValueNode>(blockVal);
                        if (valNode && valNode->getNodeType() == AST::String && valNode->getStringValue() == blockName) return decl;
                    }
                }
            }
        }
    }
    return nullptr;
}

// ============================================================================
// Stride Standard Library & Symbol Integration
// ============================================================================

StrideLibrary g_library;
ASTNode g_libraryRootTree = nullptr;
std::string g_strideRoot;

std::string findStrideRoot(const std::string &explicitRoot = "") {
    if (!explicitRoot.empty() && std::filesystem::exists(explicitRoot)) return explicitRoot;

    const char *envRoot = std::getenv("STRIDEROOT");
    if (envRoot && std::filesystem::exists(envRoot)) return std::string(envRoot);
    
    std::vector<std::string> candidates = {
        "strideroot",
        "./strideroot"
    };
    for (const auto &c : candidates) {
        if (std::filesystem::exists(c)) return c;
    }
    return "";
}

void initLibrary(const std::string &explicitRoot = "") {
    std::string sRoot = findStrideRoot(explicitRoot);
    g_strideRoot = sRoot;
    if (!sRoot.empty()) {
        try {
            g_library.initializeLibrary(sRoot);
            g_libraryRootTree = std::make_shared<AST>();
            auto members = g_library.getLibraryMembers();
            for (const auto &pair : members) {
                for (const auto &node : pair.second) {
                    g_libraryRootTree->addChild(node);
                    if (node->getNodeType() == AST::Package) {
                        for (const auto &pkgChild : node->getChildren()) {
                            g_libraryRootTree->addChild(pkgChild);
                        }
                    }
                }
            }
        } catch (...) {
            // Ignore if library path issues
        }
    }
}

// ============================================================================
// LSP Handlers
// ============================================================================

void publishDiagnostics(const std::string &uri, const std::vector<LangError> &errors, const std::string &docText) {
    std::ostringstream json;
    json << "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{";
    json << "\"uri\":\"" << escapeJson(uri) << "\",";
    json << "\"diagnostics\":[";

    // Split document lines once for all errors
    std::vector<std::string> docLines;
    {
        std::istringstream stream(docText);
        std::string l;
        while (std::getline(stream, l)) {
            docLines.push_back(l);
        }
    }

    for (size_t i = 0; i < errors.size(); i++) {
        auto err = errors[i];
        int line = (err.lineNumber > 0) ? (err.lineNumber - 1) : 0;
        int startChar = 0;
        int endChar = 100;

        std::vector<std::string> searchTokens;
        if (err.type == LangError::InvalidPort) {
            if (err.errorTokens.size() > 1) searchTokens.push_back(err.errorTokens[1]);
            if (err.errorTokens.size() > 0) searchTokens.push_back(err.errorTokens[0]);
        } else if (err.type == LangError::ReadOnlyPort || err.type == LangError::PrivatePort) {
            if (err.errorTokens.size() > 1) searchTokens.push_back(err.errorTokens[1]);
            if (err.errorTokens.size() > 0) searchTokens.push_back(err.errorTokens[0]);
        } else if (err.type == LangError::HeaderPortsWithPortsProperty || err.type == LangError::CodeWithEntitiesOrStreams || err.type == LangError::ReactionMainInput) {
            if (err.errorTokens.size() > 1) searchTokens.push_back(err.errorTokens[1]);
            if (err.errorTokens.size() > 2) searchTokens.push_back(err.errorTokens[2]);
            if (!err.errorTokens.empty()) searchTokens.push_back(err.errorTokens[0]);
        } else if (err.type == LangError::InvalidPortType) {
            if (err.errorTokens.size() > 2) searchTokens.push_back(err.errorTokens[2]);
            if (err.errorTokens.size() > 1) searchTokens.push_back(err.errorTokens[1]);
            if (err.errorTokens.size() > 0) searchTokens.push_back(err.errorTokens[0]);
        } else if (err.type == LangError::ConstraintFail) {
            if (err.errorTokens.size() > 3) searchTokens.push_back(err.errorTokens[3]);
            if (err.errorTokens.size() > 1) searchTokens.push_back(err.errorTokens[1]);
        } else if (err.type == LangError::InvalidFeatureVariant) {
            if (err.errorTokens.size() > 1) searchTokens.push_back(err.errorTokens[1]);
            if (err.errorTokens.size() > 0) searchTokens.push_back(err.errorTokens[0]);
        } else if (err.type == LangError::DuplicateSymbol) {
            if (!err.errorTokens.empty()) searchTokens.push_back(err.errorTokens[0]);
        } else if (err.type == LangError::UndeclaredSymbol) {
            if (!err.errorTokens.empty()) searchTokens.push_back(err.errorTokens[0]);
        } else if (err.type == LangError::ArrayIndexOutOfBounds || err.type == LangError::InvalidIndexType) {
            if (!err.errorTokens.empty()) searchTokens.push_back(err.errorTokens[0]);
        } else if (err.type == LangError::LossyConversion) {
            // Tokens are type names and a reason. Mark the whole stream line.
        } else {
            searchTokens = err.errorTokens;
        }

        bool foundToken = false;
        if (!docLines.empty()) {
            for (const auto &tok : searchTokens) {
                if (tok.empty()) continue;

                // Priority 1: Check the given lineNumber
                if (line >= 0 && line < (int)docLines.size()) {
                    const auto &curLineStr = docLines[line];
                    size_t pos = 0;
                    while ((pos = curLineStr.find(tok, pos)) != std::string::npos) {
                        bool wordStart = (pos == 0 || (!isalnum((unsigned char)curLineStr[pos - 1]) && curLineStr[pos - 1] != '_'));
                        size_t endPos = pos + tok.length();
                        bool wordEnd = (endPos >= curLineStr.length() || (!isalnum((unsigned char)curLineStr[endPos]) && curLineStr[endPos] != '_'));
                        if (wordStart && wordEnd) {
                            startChar = (int)pos;
                            endChar = (int)endPos;
                            foundToken = true;
                            break;
                        }
                        pos++;
                    }
                }

                // Priority 2: If not found on reported line, search following lines in the block
                if (!foundToken) {
                    for (int offset = 1; offset < 50; offset++) {
                        int checkDown = line + offset;
                        if (checkDown < (int)docLines.size()) {
                            const auto &curLineStr = docLines[checkDown];
                            size_t pos = 0;
                            while ((pos = curLineStr.find(tok, pos)) != std::string::npos) {
                                bool wordStart = (pos == 0 || (!isalnum((unsigned char)curLineStr[pos - 1]) && curLineStr[pos - 1] != '_'));
                                size_t endPos = pos + tok.length();
                                bool wordEnd = (endPos >= curLineStr.length() || (!isalnum((unsigned char)curLineStr[endPos]) && curLineStr[endPos] != '_'));
                                if (wordStart && wordEnd) {
                                    line = checkDown;
                                    startChar = (int)pos;
                                    endChar = (int)endPos;
                                    foundToken = true;
                                    break;
                                }
                                pos++;
                            }
                            if (foundToken) break;
                        }
                    }
                }

                if (foundToken) break;
            }

            if (!foundToken && line >= 0 && line < (int)docLines.size()) {
                const auto &lineStr = docLines[line];
                size_t first = lineStr.find_first_not_of(" \t\r\n");
                if (first != std::string::npos) {
                    startChar = (int)first;
                    endChar = (int)lineStr.find_last_not_of(" \t\r\n") + 1;
                } else {
                    startChar = 0;
                    endChar = (int)lineStr.length();
                }
            }
        }

        if (i > 0) json << ",";
        json << "{";
        json << "\"range\":{\"start\":{\"line\":" << line << ",\"character\":" << startChar << "},\"end\":{\"line\":" << line << ",\"character\":" << endChar << "}},";
        // 1 = Error, 2 = Warning
        json << "\"severity\":" << (err.severity == LangError::Warning ? 2 : 1) << ",";
        json << "\"source\":\"stride\",";
        std::string msg = err.getErrorText();
        // Clean up leading "In file ...:\n    Line X : " prefix if present for cleaner IDE presentation
        size_t colonPos = msg.find(" : ");
        if (colonPos != std::string::npos) {
            msg = msg.substr(colonPos + 3);
        }
        if (msg.empty()) {
            msg = "Syntax or semantic validation error";
            if (!err.errorTokens.empty()) {
                msg = "";
                for (const auto &tok : err.errorTokens) {
                    if (!msg.empty()) msg += " ";
                    msg += tok;
                }
            }
        }
        json << "\"message\":\"" << escapeJson(msg) << "\"";
        json << "}";
    }

    json << "]}}";
    sendLspResponse(json.str());
}

#if defined(_MSC_VER)
static bool safeResolveProcess(CodeResolver *resolver) {
    __try {
        resolver->process();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
#else
static bool safeResolveProcess(CodeResolver *resolver) {
    try {
        resolver->process();
        return true;
    } catch (...) {
        return false;
    }
}
#endif

// DigitalIO::DigitalOut, DigitalIn and Led take `pin: Rig::Name`, which is no
// port of theirs: the compiler's GPIO pass (GpioConfigurator) replaces it with the
// pin's address ports before validation. The server runs the validator without
// that pass, so it would report `pin` as an invalid port.
bool isCompilerFilledPinPort(const LangError &err) {
    if (err.type != LangError::InvalidPort || err.errorTokens.size() < 2) return false;
    if (err.errorTokens[1] != "pin") return false;
    std::string type = err.errorTokens[0];
    auto sep = type.rfind("::");
    if (sep != std::string::npos) {
        if (type.substr(0, sep) != "DigitalIO") return false;
        type = type.substr(sep + 2);
    }
    return type == "DigitalOut" || type == "DigitalIn" || type == "Led";
}

void analyzeDocument(DocumentState &doc) {
    std::string currentPath = uriToPath(doc.uri);
    std::filesystem::path currentFilePath(currentPath);
    std::filesystem::path currentDir = currentFilePath.parent_path();
    std::vector<std::string> importPaths;

    std::string tempFile = getTempFilePath();
    {
        std::ofstream out(tempFile, std::ios::binary);
        out << doc.text;
    }

    doc.errors.clear();
    doc.tree = AST::parseFile(tempFile.c_str(), currentPath.c_str());
    if (doc.tree) {
        doc.importedTree = std::make_shared<AST>();
        loadImportsForDocument(doc.uri, doc.tree, doc.importedTree, &doc.importedByNs);
        for (const auto &d : getImportSearchDirs(doc.uri, doc.tree)) {
            importPaths.push_back(d.string());
        }

        // 0. Resolve features and conditional compilation on a working validation AST
        ASTNode valTree = AST::parseFile(tempFile.c_str(), currentPath.c_str());
        if (valTree) {
            try {
                FeatureResolver featureResolver(valTree);
                if (!featureResolver.process()) {
                    for (const auto &err : featureResolver.getErrors()) {
                        if (err.filename == tempFile ||
                            err.filename == doc.uri ||
                            err.filename.empty() ||
                            err.filename == currentPath) {
                            doc.errors.push_back(err);
                        }
                    }
                }
            } catch (...) {
                // Safety catch
            }
        }

        // Qualified names reach a declaration through an import: `Pid::Pid` after
        // `import Control::Pid as Pid` names the Pid of package Control::Pid. The
        // compiler rewrites such qualifiers to the package path while it inserts
        // library objects; do the same here so validation finds the declaration.
        if (valTree && doc.importedTree) {
            std::map<std::string, std::vector<ASTNode>> objects;
            objects[""] = doc.importedTree->getChildren();
            std::function<void(const ASTNode &)> canonicalize = [&](const ASTNode &node) {
                if (!node) return;
                const auto type = node->getNodeType();
                if (type == AST::Import || type == AST::Platform) return;
                if ((type == AST::Function || type == AST::Entity || type == AST::Array) &&
                    !node->getNamespaceList().empty()) {
                    try {
                        ASTFunctions::canonicalizeQualifier(node, nullptr, valTree, objects);
                    } catch (...) {
                    }
                }
                if (type == AST::Property) {
                    canonicalize(std::static_pointer_cast<PropertyNode>(node)->getValue());
                }
                for (const auto &child : node->getChildren()) canonicalize(child);
            };
            for (const auto &child : valTree->getChildren()) canonicalize(child);
        }

        // Build combined tree with standard library, imported library, and document symbols
        ASTNode combinedTree = std::make_shared<AST>();
        if (g_libraryRootTree) {
            for (const auto &libChild : g_libraryRootTree->getChildren()) {
                combinedTree->addChild(libChild);
            }
        }
        if (doc.importedTree) {
            for (const auto &impChild : doc.importedTree->getChildren()) {
                combinedTree->addChild(impChild);
            }
        }
        ASTNode sourceForValidation = valTree ? valTree : doc.tree;
        for (const auto &docChild : sourceForValidation->getChildren()) {
            combinedTree->addChild(docChild);
            auto decl = std::dynamic_pointer_cast<DeclarationNode>(docChild);
            if (decl) {
                std::string ent = decl->getEntityType();
                if (ent == "_domainDefinition" || ent == "gameDefinition" || ent == "domainDeclaration" || ent == "_domainDeclaration" || ent == "domainDefinition") {
                    for (const std::string &propName : {"inputs", "outputs"}) {
                        auto propVal = decl->getPropertyValue(propName);
                        if (propVal) {
                            for (const auto &c : propVal->getChildren()) {
                                combinedTree->addChild(c);
                            }
                        }
                    }
                }
            }
        }

        // 1. Validate AST types using ASTValidation from strideutils
        try {
            std::vector<LangError> valErrors;
            ASTValidation::validateTypes(sourceForValidation, valErrors, {}, combinedTree, {}, "");
            for (const auto &err : valErrors) {
                // A bare record value (`clocks: { ... }`) parses as a declaration with
                // no type; validateTypes reports it as unknown type ''. It is not an error.
                if (err.type == LangError::UnknownType &&
                    (err.errorTokens.empty() || err.errorTokens[0].empty())) {
                    continue;
                }
                doc.errors.push_back(err);
            }
        } catch (...) {
            // Safety catch
        }

        // 2. Validate shadowing and data types
        try {
            std::vector<LangError> otherErrors;
            ASTValidation::validateShadowing(combinedTree, otherErrors);
            ASTValidation::validateDataTypes(combinedTree, otherErrors);
            for (const auto &err : otherErrors) {
                if (err.filename.empty() || err.filename == tempFile ||
                    err.filename == doc.uri || err.filename == currentPath) {
                    doc.errors.push_back(err);
                }
            }
        } catch (...) {
            // Safety catch
        }

        // 3. Run CodeResolver and full CodeValidator on resolved AST.
        // Validates symbol uniqueness, array bounds/sizes, stream sizes, constraints,
        // and detects lossy conversions.
        // Hardware description files are read by the hardware resolver, not compiled as
        // programs, and resolving them needs the platform of the program that uses them,
        // so they skip this stage: files under strideroot/platforms, and files with no
        // `use` of their own that declare hardware (a rig next to its program).
        bool isHardwareFile = isHardwareDescriptionFile(doc.uri, doc.tree);
        if (!g_strideRoot.empty() && doc.errors.empty() && valTree && !isHardwareFile) {
            try {
                // A program without `use` runs on Desktop: add the system node the
                // compiler adds, so the resolver loads Desktop's framework.
                if (ASTQuery::getSystemNodes(valTree).empty()) {
                    valTree->addChild(std::make_shared<SystemNode>("Desktop", 1, 0, currentPath.c_str(), 0));
                }
                ASTFunctions::preprocess(valTree, nullptr, importPaths, g_strideRoot);
                CodeResolver resolver(valTree, g_strideRoot);
                if (safeResolveProcess(&resolver)) {
                    CodeValidator validator(valTree, CodeValidator::NO_RATE_VALIDATION);
                    for (const auto &err : validator.getErrors()) {
                        if (err.filename == tempFile ||
                            err.filename == doc.uri ||
                            err.filename.empty() ||
                            err.filename == currentPath) {
                            doc.errors.push_back(err);
                        }
                    }
                    for (const auto &warning : validator.getWarnings()) {
                        if (warning.filename == tempFile ||
                            warning.filename == doc.uri ||
                            warning.filename.empty() ||
                            warning.filename == currentPath) {
                            doc.errors.push_back(warning);
                        }
                    }
                }
            } catch (...) {
                // Resolver / validator safety catch
            }
        }
    } else {
        auto parseErrors = AST::getParseErrors();
        doc.errors.insert(doc.errors.end(), parseErrors.begin(), parseErrors.end());
    }

    std::remove(tempFile.c_str());

    // Deduplicate errors and warnings before publishing
    std::vector<LangError> uniqueErrors;
    std::set<std::tuple<int, int, std::string>> seenErrors;
    for (const auto &err : doc.errors) {
        if (isCompilerFilledPinPort(err)) continue;
        std::string tokStr;
        for (const auto &t : err.errorTokens) tokStr += t + ";";
        auto key = std::make_tuple((int)err.type, err.lineNumber, tokStr);
        if (seenErrors.insert(key).second) {
            uniqueErrors.push_back(err);
        }
    }
    doc.errors = std::move(uniqueErrors);

    publishDiagnostics(doc.uri, doc.errors, doc.text);
}

bool isPositionInStringOrComment(const std::string &text, int targetLine, int targetChar) {
    int curLine = 0;
    int curChar = 0;
    bool inComment = false;
    char inString = 0;
    bool escape = false;

    for (size_t i = 0; i < text.size(); i++) {
        char c = text[i];
        if (curLine == targetLine && curChar == targetChar) {
            return (inComment || inString != 0 || c == '"' || c == '\'' || c == '#');
        }

        if (inComment) {
            if (c == '\n') {
                inComment = false;
                curLine++;
                curChar = 0;
            } else {
                curChar++;
            }
            continue;
        }

        if (inString != 0) {
            if (escape) {
                escape = false;
            } else if (c == '\\') {
                escape = true;
            } else if (c == inString) {
                inString = 0;
            }
            if (c == '\n') {
                curLine++;
                curChar = 0;
            } else {
                curChar++;
            }
            continue;
        }

        if (c == '#') {
            inComment = true;
            curChar++;
        } else if (c == '"' || c == '\'') {
            inString = c;
            curChar++;
        } else if (c == '\n') {
            curLine++;
            curChar = 0;
        } else {
            curChar++;
        }
    }
    return (inComment || inString != 0);
}

std::shared_ptr<DeclarationNode> findSymbolOrType(const std::string &token, const ScopeStack &scopeStack, ASTNode docTree, ASTNode importedTree = nullptr) {
    std::shared_ptr<DeclarationNode> decl = nullptr;
    if (docTree) {
        decl = ASTQuery::findDeclarationByName(token, scopeStack, docTree);
        if (!decl) decl = ASTQuery::findTypeDeclarationByName(token, scopeStack, docTree);
        if (!decl) {
            for (const auto &child : docTree->getChildren()) {
                auto d = std::dynamic_pointer_cast<DeclarationNode>(child);
                if (d) {
                    std::string ent = d->getEntityType();
                    if (ent == "_domainDefinition" || ent == "gameDefinition" || ent == "domainDeclaration" || ent == "_domainDeclaration" || ent == "domainDefinition") {
                        for (const std::string &p : {"inputs", "outputs"}) {
                            auto pVal = d->getPropertyValue(p);
                            if (pVal) {
                                for (const auto &c : pVal->getChildren()) {
                                    auto cDecl = std::dynamic_pointer_cast<DeclarationNode>(c);
                                    if (cDecl && cDecl->getName() == token) {
                                        decl = cDecl;
                                        break;
                                    }
                                }
                            }
                            if (decl) break;
                        }
                    }
                }
                if (decl) break;
            }
        }
    }
    if (!decl && importedTree) {
        decl = ASTQuery::findDeclarationByName(token, {}, importedTree);
        if (!decl) decl = ASTQuery::findTypeDeclarationByName(token, {}, importedTree);
    }
    if (!decl && g_libraryRootTree) {
        decl = ASTQuery::findDeclarationByName(token, {}, g_libraryRootTree);
        if (!decl) decl = ASTQuery::findTypeDeclarationByName(token, {}, g_libraryRootTree);
    }
    if (!decl) {
        decl = g_library.findTypeInLibrary(token);
    }

    if (!decl) {
        static const std::unordered_map<std::string, std::string> ALIASES = {
            {"constant", "_Constant"}, {"_Constant", "_Constant"},
            {"module", "_Module"}, {"_Module", "_Module"},
            {"reaction", "_Reaction"}, {"_Reaction", "_Reaction"},
            {"loop", "_Loop"}, {"_Loop", "_Loop"},
            {"state", "_StateType"}, {"_StateType", "_StateType"},
            {"transition", "_TransitionType"}, {"_TransitionType", "_TransitionType"},
            {"signal", "_Signal"}, {"_Signal", "_Signal"},
            {"port", "_Port"}, {"_Port", "_Port"},
            {"switch", "_Switch"}, {"_Switch", "_Switch"},
            {"gameDefinition", "_GameDefinitionType"},
            {"playerType", "_PlayerTypeType"},
            {"supply", "_SupplyType"},
            {"entityType", "_EntityTypeType"},
            {"board", "_BoardType"},
            {"boardSection", "_BoardSectionType"},
            {"action", "_ActionType"},
            {"dict", "_DictionaryType"}
        };
        auto aIt = ALIASES.find(token);
        if (aIt != ALIASES.end()) {
            std::string alias = aIt->second;
            if (docTree) {
                decl = ASTQuery::findDeclarationByName(alias, scopeStack, docTree);
                if (!decl) decl = ASTQuery::findTypeDeclarationByName(alias, scopeStack, docTree);
            }
            if (!decl && importedTree) {
                decl = ASTQuery::findDeclarationByName(alias, {}, importedTree);
                if (!decl) decl = ASTQuery::findTypeDeclarationByName(alias, {}, importedTree);
            }
            if (!decl && g_libraryRootTree) {
                decl = ASTQuery::findDeclarationByName(alias, {}, g_libraryRootTree);
                if (!decl) decl = ASTQuery::findTypeDeclarationByName(alias, {}, g_libraryRootTree);
            }
            if (!decl) decl = g_library.findTypeInLibrary(alias);
        }
    }

    if (!decl) {
        // Generic scan for typeName: "token" in doc, imported, and library trees
        auto matchTypeNameInTree = [&](ASTNode tree) -> std::shared_ptr<DeclarationNode> {
            if (!tree) return nullptr;
            for (const auto &node : tree->getChildren()) {
                if (node->getNodeType() == AST::Declaration) {
                    auto d = std::static_pointer_cast<DeclarationNode>(node);
                    ASTNode tn = d->getPropertyValue("typeName");
                    if (tn && tn->getNodeType() == AST::String) {
                        if (std::static_pointer_cast<ValueNode>(tn)->getStringValue() == token) {
                            return d;
                        }
                    }
                }
            }
            return nullptr;
        };
        if (docTree) decl = matchTypeNameInTree(docTree);
        if (!decl && importedTree) decl = matchTypeNameInTree(importedTree);
        if (!decl && g_libraryRootTree) decl = matchTypeNameInTree(g_libraryRootTree);
    }
    return decl;
}

std::string formatAllowedTypes(ASTNode allowedNode) {
    if (!allowedNode) return "";
    if (allowedNode->getNodeType() == AST::Declaration) {
        auto decl = std::static_pointer_cast<DeclarationNode>(allowedNode);
        std::string entityType = decl->getEntityType();
        if (entityType == "constrainedEntity" || entityType == "constrainedList") {
            auto allowedProps = decl->getPropertyValue("allowed");
            if (allowedProps) {
                std::string inner = formatAllowedTypes(allowedProps);
                if (entityType == "constrainedList") {
                    return "List of [" + inner + "]";
                }
                return inner;
            }
        } else if (entityType == "constrainedInt") {
            std::string res = "int";
            auto minVal = decl->getPropertyValue("minimum");
            auto maxVal = decl->getPropertyValue("maximum");
            if (minVal || maxVal) {
                res += " (";
                if (minVal) res += "min: " + minVal->toText(0, 0, false);
                if (minVal && maxVal) res += ", ";
                if (maxVal) res += "max: " + maxVal->toText(0, 0, false);
                res += ")";
            }
            return res;
        } else if (entityType == "constrainedReal") {
            std::string res = "real";
            auto minVal = decl->getPropertyValue("minimum");
            auto maxVal = decl->getPropertyValue("maximum");
            if (minVal || maxVal) {
                res += " (";
                if (minVal) res += "min: " + minVal->toText(0, 0, false);
                if (minVal && maxVal) res += ", ";
                if (maxVal) res += "max: " + maxVal->toText(0, 0, false);
                res += ")";
            }
            return res;
        } else if (entityType == "constrainedString") {
            return "string";
        }
    } else if (allowedNode->getNodeType() == AST::List) {
        std::string res;
        for (const auto &child : allowedNode->getChildren()) {
            std::string item = formatAllowedTypes(child);
            if (!item.empty()) {
                if (!res.empty()) res += ", ";
                res += item;
            }
        }
        return res;
    } else if (allowedNode->getNodeType() == AST::Entity) {
        return std::static_pointer_cast<EntityNode>(allowedNode)->getName();
    }
    std::string text = allowedNode->toText(0, 0, false);
    for (char &c : text) { if (c == '\n' || c == '\r' || c == '\t') c = ' '; }
    while (text.find("  ") != std::string::npos) {
        text.replace(text.find("  "), 2, " ");
    }
    return text;
}

std::string formatArrayDims(std::shared_ptr<ArrayNode> arrNode, size_t *outTotalElements = nullptr) {
    if (outTotalElements) *outTotalElements = 0;
    if (!arrNode || !arrNode->index()) return "";
    const auto &elems = arrNode->index()->getChildren();
    if (elems.empty()) return "";

    std::string dims = "[";
    bool allInts = true;
    size_t total = 1;
    for (size_t i = 0; i < elems.size(); i++) {
        if (i > 0) dims += ", ";
        if (elems[i]->getNodeType() == AST::Int) {
            auto val = std::static_pointer_cast<ValueNode>(elems[i])->getIntValue();
            dims += std::to_string(val);
            if (val >= 0) {
                total *= static_cast<size_t>(val);
            } else {
                allInts = false;
            }
        } else {
            allInts = false;
            dims += elems[i]->toText(0, 0, false);
        }
    }
    dims += "]";
    if (allInts && outTotalElements) {
        *outTotalElements = total;
    }
    return dims;
}

std::string renderDeclarationHover(std::shared_ptr<DeclarationNode> decl, const std::string &token, const std::string &docUri) {
    if (!decl) return "";
    std::ostringstream md;

    std::string declName = decl->getName();
    std::string entityType = decl->getEntityType();
    bool isArray = (decl->getNodeType() == AST::ArrayDeclaration);
    std::shared_ptr<ArrayNode> arrNode = isArray ? decl->getArrayIndex() : nullptr;
    size_t totalElements = 0;
    std::string arrayDims = formatArrayDims(arrNode, &totalElements);
    
    ASTNode typeNameVal = decl->getPropertyValue("typeName");
    std::string typeNameStr = "";
    if (typeNameVal && typeNameVal->getNodeType() == AST::String) {
        typeNameStr = std::static_pointer_cast<ValueNode>(typeNameVal)->getStringValue();
    }

    md << "```stride\n";
    if (entityType == "constant" && isArray) {
        md << "constant array " << declName << arrayDims;
    } else if (isArray) {
        md << entityType << " array " << declName << arrayDims;
    } else if (entityType == "type") {
        md << "type " << declName;
        if (!typeNameStr.empty() && typeNameStr != declName) {
            md << " (typeName: \"" << typeNameStr << "\")";
        }
    } else if (entityType == "frameworkDataType") {
        md << "frameworkDataType " << declName;
    } else if (entityType == "alias") {
        md << "alias " << declName;
    } else if (entityType == "typeClass") {
        md << "typeClass " << declName;
    } else if (entityType == "feature") {
        md << "feature " << declName;
    } else {
        md << entityType << " " << declName;
    }
    md << "\n```\n";

    if (entityType == "feature") {
        md << "- **Kind**: `feature`\n";
        ASTNode varVal = decl->getPropertyValue("variants");
        if (varVal && varVal->getNodeType() == AST::List) {
            std::string varStr = "[ ";
            bool first = true;
            for (const auto &c : varVal->getChildren()) {
                if (!first) varStr += ", ";
                first = false;
                varStr += c->toText(0, 0, false);
            }
            varStr += " ]";
            md << "- **Variants**: `" << varStr << "`\n";
        }
        ASTNode defVal = decl->getPropertyValue("default");
        if (defVal) {
            md << "- **Default**: `" << defVal->toText(0, 0, false) << "`\n";
        }
        md << "\n";
    }

    ASTNode condNode = decl->getCompilerProperty("_feature_condition");
    if (condNode) {
        md << "**Condition**: `@with(" << condNode->toText(0, 0, false) << ")`\n\n";
    }

    // Detailed metadata for constant array or scalar constant
    if (entityType == "constant" && isArray) {
        md << "- **Kind**: `constant array`\n";
        if (!arrayDims.empty()) {
            md << "- **Dimensions**: `" << arrayDims << "`";
            if (totalElements > 0) {
                md << " (" << totalElements << " elements)";
            }
            md << "\n";
        }
        ASTNode valNode = decl->getPropertyValue("value");
        if (valNode && valNode->getNodeType() == AST::List) {
            size_t count = valNode->getChildren().size();
            std::string valPreview = "[ ";
            size_t previewLimit = std::min(count, (size_t)8);
            for (size_t i = 0; i < previewLimit; i++) {
                if (i > 0) valPreview += ", ";
                valPreview += valNode->getChildren()[i]->toText(0, 0, false);
            }
            if (count > previewLimit) {
                valPreview += ", ... (" + std::to_string(count) + " items) ";
            } else {
                valPreview += " ";
            }
            valPreview += "]";
            md << "- **Elements (" << count << ")**: `" << valPreview << "`\n";
        }
        md << "\n";
    } else if (entityType == "constant" && !isArray) {
        md << "- **Kind**: `constant`\n";
        ASTNode valNode = decl->getPropertyValue("value");
        if (valNode) {
            md << "- **Value**: `" << valNode->toText(0, 0, false) << "`\n";
        }
        md << "\n";
    }

    // Meta documentation
    std::string meta = extractMetaDoc(decl);
    if (!meta.empty()) {
        md << "*" << meta << "*\n\n";
    }

    // Special handling for alias (show target entity)
    if (entityType == "alias") {
        ASTNode entityVal = decl->getPropertyValue("entity");
        if (entityVal) {
            md << "- **Target Entity / Type**: `" << entityVal->toText(0, 0, false) << "`\n\n";
        }
    }

    // Special handling for frameworkDataType (show kind and bits)
    if (entityType == "frameworkDataType") {
        ASTNode kindVal = decl->getPropertyValue("kind");
        ASTNode bitsVal = decl->getPropertyValue("bits");
        if (kindVal) {
            md << "- **Kind**: `" << kindVal->toText(0, 0, false) << "`\n";
        }
        if (bitsVal) {
            md << "- **Bit Size**: `" << bitsVal->toText(0, 0, false) << "`\n";
        }
        md << "\n";
    }

    // Special handling for typeClass (show allowed member types)
    if (entityType == "typeClass") {
        ASTNode typesVal = decl->getPropertyValue("types");
        if (typesVal) {
            md << "- **Allowed Types**: `" << typesVal->toText(0, 0, false) << "`\n\n";
        }
    }

    // Special handling for typeProperty / property (show allowed types, default, required)
    if (entityType == "typeProperty" || entityType == "property") {
        ASTNode allowedVal = decl->getPropertyValue("allowedTypes");
        if (!allowedVal) allowedVal = decl->getPropertyValue("types");
        if (!allowedVal) allowedVal = decl->getPropertyValue("type");
        if (allowedVal) {
            std::string typesStr = formatAllowedTypes(allowedVal);
            if (!typesStr.empty()) {
                md << "- **Allowed Types**: `" << typesStr << "`\n";
            }
        }
        ASTNode reqVal = decl->getPropertyValue("required");
        if (reqVal) {
            std::string reqStr = reqVal->toText(0, 0, false);
            for (char &c : reqStr) c = tolower(c);
            bool isReq = (reqStr.find("on") != std::string::npos || reqStr.find("true") != std::string::npos);
            md << "- **Required**: `" << (isReq ? "on (true)" : "off (false)") << "`\n";
        }
        ASTNode defVal = decl->getPropertyValue("default");
        if (defVal && defVal->getNodeType() != AST::None) {
            std::string defStr = defVal->toText(0, 0, false);
            md << "- **Default**: `" << defStr << "`\n";
        }
        md << "\n";
    }

    // Inherits
    ASTNode inheritsVal = decl->getPropertyValue("inherits");
    std::vector<std::string> inheritsList;
    if (inheritsVal && inheritsVal->getNodeType() == AST::List) {
        for (const auto &inhChild : inheritsVal->getChildren()) {
            if (inhChild->getNodeType() == AST::Entity) {
                inheritsList.push_back(std::static_pointer_cast<EntityNode>(inhChild)->getName());
            } else if (inhChild->getNodeType() == AST::String) {
                inheritsList.push_back(std::static_pointer_cast<ValueNode>(inhChild)->getStringValue());
            }
        }
    }
    if (!inheritsList.empty()) {
        md << "**Inherits from**: ";
        for (size_t i = 0; i < inheritsList.size(); i++) {
            if (i > 0) md << ", ";
            md << "`" << inheritsList[i] << "`";
        }
        md << "\n\n";
    }

    auto renderPropItem = [](std::shared_ptr<DeclarationNode> propDecl) -> std::string {
        std::ostringstream pm;
        std::string pName = propDecl->getName();
        ASTNode nameVal = propDecl->getPropertyValue("name");
        if (nameVal && nameVal->getNodeType() == AST::String) {
            pName = std::static_pointer_cast<ValueNode>(nameVal)->getStringValue();
        }
        pm << "- `" << pName << ":`";

        ASTNode allowedVal = propDecl->getPropertyValue("allowedTypes");
        if (!allowedVal) allowedVal = propDecl->getPropertyValue("types");
        if (!allowedVal) allowedVal = propDecl->getPropertyValue("type");
        if (allowedVal) {
            std::string tText = formatAllowedTypes(allowedVal);
            if (!tText.empty()) {
                pm << " `" << tText << "`";
            }
        }

        ASTNode reqVal = propDecl->getPropertyValue("required");
        if (reqVal) {
            std::string reqStr = reqVal->toText(0, 0, false);
            for (char &c : reqStr) c = tolower(c);
            if (reqStr.find("on") != std::string::npos || reqStr.find("true") != std::string::npos) {
                pm << " *(required)*";
            }
        }

        ASTNode defVal = propDecl->getPropertyValue("default");
        if (defVal && defVal->getNodeType() != AST::None) {
            std::string defStr = defVal->toText(0, 0, false);
            pm << " *(default: " << defStr << ")*";
        }

        std::string pMeta = extractMetaDoc(propDecl);
        if (!pMeta.empty()) {
            pm << "\n  *" << pMeta << "*";
        }
        pm << "\n";
        return pm.str();
    };

    // Properties declared on this type
    ASTNode propsVal = decl->getPropertyValue("properties");
    std::vector<std::shared_ptr<DeclarationNode>> declaredProps;
    if (propsVal && propsVal->getNodeType() == AST::List) {
        for (const auto &pChild : propsVal->getChildren()) {
            if (pChild->getNodeType() == AST::Declaration) {
                declaredProps.push_back(std::static_pointer_cast<DeclarationNode>(pChild));
            }
        }
    }

    if (!declaredProps.empty()) {
        md << "#### Allowed Properties:\n";
        for (const auto &p : declaredProps) {
            md << renderPropItem(p);
        }
        md << "\n";
    }

    // Inherited Properties
    if (!inheritsList.empty()) {
        bool renderedInheritedHeader = false;
        for (const auto &parentName : inheritsList) {
            std::shared_ptr<DeclarationNode> parentDecl = nullptr;
            if (g_libraryRootTree) {
                parentDecl = ASTQuery::findDeclarationByName(parentName, {}, g_libraryRootTree);
            }
            if (!parentDecl) {
                parentDecl = g_library.findTypeInLibrary(parentName);
            }
            if (parentDecl) {
                ASTNode parentPropsVal = parentDecl->getPropertyValue("properties");
                if (parentPropsVal && parentPropsVal->getNodeType() == AST::List && !parentPropsVal->getChildren().empty()) {
                    if (!renderedInheritedHeader) {
                        md << "#### Inherited Properties:\n";
                        renderedInheritedHeader = true;
                    }
                    md << "**From `" << parentName << "`**:\n";
                    for (const auto &pChild : parentPropsVal->getChildren()) {
                        if (pChild->getNodeType() == AST::Declaration) {
                            md << renderPropItem(std::static_pointer_cast<DeclarationNode>(pChild));
                        }
                    }
                    md << "\n";
                }
            }
        }
    }

    // Regular properties (for module/signal/etc.) if not a schema type
    if (entityType != "type" && declaredProps.empty()) {
        auto regularProps = decl->getProperties();
        if (!regularProps.empty()) {
            md << "#### Properties:\n";
            for (const auto &p : regularProps) {
                if (p && p->getName() != "meta") {
                    md << "- `" << p->getName() << "`\n";
                }
            }
            md << "\n";
        }
    }

    // Source file link
    if (!decl->getFilename().empty() && decl->getFilename() != docUri && decl->getFilename() != uriToPath(docUri)) {
        std::error_code ec;
        std::filesystem::path p = std::filesystem::absolute(decl->getFilename(), ec);
        if (ec) p = std::filesystem::path(decl->getFilename());
        md << "\xF0\x9F\x93\x8D" " *Defined in " << p.filename().string() << "*\n";
    }

    return md.str();
}

struct EnclosingDeclarationInfo {
    std::string kind;
    std::string name;
    bool isFunctionCall = false;
    std::string functionName;
    std::string arraySpec;
    bool isArray = false;
};

EnclosingDeclarationInfo getEnclosingDeclarationInfo(const std::string &docText, int line, int character, ASTNode docTree) {
    EnclosingDeclarationInfo res;

    // 1. Check if inside function/action call on current line
    std::istringstream lStream(docText);
    std::string lineStr;
    int curL = 0;
    std::string beforeCursor = "";
    while (std::getline(lStream, lineStr)) {
        if (!lineStr.empty() && lineStr.back() == '\r') lineStr.pop_back();
        if (curL == line) {
            int endPos = std::min((int)lineStr.size(), std::max(0, character));
            beforeCursor = lineStr.substr(0, endPos);
            break;
        }
        curL++;
    }

    int parenDepth = 0;
    int lastOpenParen = -1;
    for (int i = 0; i < (int)beforeCursor.size(); i++) {
        if (beforeCursor[i] == '(') {
            parenDepth++;
            lastOpenParen = i;
        } else if (beforeCursor[i] == ')') {
            if (parenDepth > 0) parenDepth--;
        }
    }

    if (parenDepth > 0 && lastOpenParen >= 0) {
        int p = lastOpenParen - 1;
        while (p >= 0 && (beforeCursor[p] == ' ' || beforeCursor[p] == '\t' || beforeCursor[p] == ']')) {
            if (beforeCursor[p] == ']') {
                while (p >= 0 && beforeCursor[p] != '[') p--;
                p--;
            } else {
                p--;
            }
        }
        int endName = p + 1;
        while (p >= 0 && (isalnum((unsigned char)beforeCursor[p]) || beforeCursor[p] == '_')) {
            p--;
        }
        int startName = p + 1;
        if (startName < endName) {
            res.isFunctionCall = true;
            res.functionName = beforeCursor.substr(startName, endName - startName);
            return res;
        }
    }

    // 2. Find enclosing block declaration { ... }
    int targetOffset = 0;
    {
        std::istringstream stream(docText);
        std::string curL;
        int curLNum = 0;
        while (curLNum < line && std::getline(stream, curL)) {
            targetOffset += (int)curL.size() + 1;
            curLNum++;
        }
        targetOffset += character;
    }

    int bestSpan = 1e9;
    std::regex declHeaderRegex(R"(\b([_a-zA-Z0-9]+)(?:\s+([_a-zA-Z0-9]+))?(?:\s*\[([^\]]*)\])?(?:\s*@\s*[_a-zA-Z0-9]+)?\s*(?=\{))");
    auto words_begin = std::sregex_iterator(docText.begin(), docText.end(), declHeaderRegex);
    auto words_end = std::sregex_iterator();

    for (std::sregex_iterator i = words_begin; i != words_end; ++i) {
        std::smatch match = *i;
        int headerStart = (int)match.position();
        int headerEnd = headerStart + (int)match.length();

        int openCount = 1;
        int bEnd = headerEnd + 1;
        while (bEnd < (int)docText.size() && openCount > 0) {
            if (docText[bEnd] == '{') openCount++;
            else if (docText[bEnd] == '}') openCount--;
            bEnd++;
        }

        if (targetOffset >= headerEnd && targetOffset <= bEnd) {
            int span = bEnd - headerEnd;
            if (span < bestSpan) {
                bestSpan = span;
                res.kind = match[1].str();
                res.name = match[2].matched ? match[2].str() : "";
                if (match[3].matched) {
                    res.arraySpec = match[3].str();
                    res.isArray = true;
                } else {
                    res.arraySpec = "";
                    res.isArray = false;
                }
            }
        }
    }

    if (docTree) {
        int targetLine = line + 1;
        std::function<void(ASTNode)> traverse = [&](ASTNode node) {
            if (!node) return;
            auto decl = std::dynamic_pointer_cast<DeclarationNode>(node);
            if (decl) {
                int sLine = decl->getLine();
                int eLine = decl->getEndLine() > 0 ? decl->getEndLine() : sLine;
                if (sLine <= targetLine && eLine >= targetLine) {
                    int span = eLine - sLine;
                    if (span < bestSpan) {
                        bestSpan = span;
                        res.kind = decl->getEntityType();
                        res.name = decl->getName();
                        if (decl->getNodeType() == AST::ArrayDeclaration) {
                            res.isArray = true;
                        }
                    }
                }
            }
            for (const auto &child : node->getChildren()) {
                traverse(child);
            }
        };
        traverse(docTree);
    }

    return res;
}

std::shared_ptr<DeclarationNode> findPropertyInDeclaration(std::shared_ptr<DeclarationNode> tDecl, const std::string &propName) {
    if (!tDecl) return nullptr;
    ASTNode propsNode = tDecl->getPropertyValue("properties");
    if (propsNode && propsNode->getNodeType() == AST::List) {
        for (const auto &child : propsNode->getChildren()) {
            if (child->getNodeType() == AST::Declaration) {
                auto p = std::static_pointer_cast<DeclarationNode>(child);
                std::string pName = p->getName();
                ASTNode nameVal = p->getPropertyValue("name");
                if (nameVal && nameVal->getNodeType() == AST::String) {
                    pName = std::static_pointer_cast<ValueNode>(nameVal)->getStringValue();
                }
                if (pName == propName) {
                    return p;
                }
            }
        }
    }
    return nullptr;
}

std::string renderPropertyHover(
    const std::string &propName,
    const std::string &enclosingKind,
    const ScopeStack &scopeStack,
    ASTNode docTree,
    ASTNode importedTree,
    const std::string &docUri,
    const EnclosingDeclarationInfo &encInfo = {}
) {
    std::shared_ptr<DeclarationNode> propDecl = nullptr;
    std::string declaredInType = "";

    auto findPropInDecl = [&](std::shared_ptr<DeclarationNode> tDecl) -> std::shared_ptr<DeclarationNode> {
        if (!tDecl) return nullptr;
        ASTNode propsNode = tDecl->getPropertyValue("properties");
        if (propsNode && propsNode->getNodeType() == AST::List) {
            for (const auto &child : propsNode->getChildren()) {
                if (child->getNodeType() == AST::Declaration) {
                    auto p = std::static_pointer_cast<DeclarationNode>(child);
                    std::string pName = p->getName();
                    ASTNode nameVal = p->getPropertyValue("name");
                    if (nameVal && nameVal->getNodeType() == AST::String) {
                        pName = std::static_pointer_cast<ValueNode>(nameVal)->getStringValue();
                    }
                    if (pName == propName) {
                        return p;
                    }
                }
            }
        }
        return nullptr;
    };

    std::shared_ptr<DeclarationNode> typeDecl = nullptr;
    if (!enclosingKind.empty()) {
        typeDecl = findSymbolOrType(enclosingKind, scopeStack, docTree, importedTree);
        if (!typeDecl) typeDecl = ASTQuery::findTypeDeclarationByName(enclosingKind, scopeStack, docTree);
        if (!typeDecl && importedTree) typeDecl = ASTQuery::findTypeDeclarationByName(enclosingKind, {}, importedTree);
        if (!typeDecl && g_libraryRootTree) typeDecl = ASTQuery::findTypeDeclarationByName(enclosingKind, {}, g_libraryRootTree);
        if (!typeDecl) typeDecl = g_library.findTypeInLibrary(enclosingKind);
    }

    if (typeDecl) {
        propDecl = findPropInDecl(typeDecl);
        if (propDecl) {
            declaredInType = typeDecl->getName();
        } else {
            // BFS inherited types
            std::vector<std::string> queue;
            std::set<std::string> visited;
            auto inhVal = typeDecl->getPropertyValue("inherits");
            if (inhVal && inhVal->getNodeType() == AST::List) {
                for (const auto &inhChild : inhVal->getChildren()) {
                    if (inhChild->getNodeType() == AST::Entity) {
                        queue.push_back(std::static_pointer_cast<EntityNode>(inhChild)->getName());
                    } else if (inhChild->getNodeType() == AST::String) {
                        queue.push_back(std::static_pointer_cast<ValueNode>(inhChild)->getStringValue());
                    }
                }
            }
            while (!queue.empty()) {
                std::string pName = queue.front();
                queue.erase(queue.begin());
                if (visited.count(pName)) continue;
                visited.insert(pName);
                auto pDecl = findSymbolOrType(pName, scopeStack, docTree, importedTree);
                if (!pDecl && g_libraryRootTree) pDecl = ASTQuery::findTypeDeclarationByName(pName, {}, g_libraryRootTree);
                if (!pDecl) pDecl = g_library.findTypeInLibrary(pName);
                if (pDecl) {
                    propDecl = findPropInDecl(pDecl);
                    if (propDecl) {
                        declaredInType = pName;
                        break;
                    }
                    auto pInh = pDecl->getPropertyValue("inherits");
                    if (pInh && pInh->getNodeType() == AST::List) {
                        for (const auto &inhChild : pInh->getChildren()) {
                            if (inhChild->getNodeType() == AST::Entity) {
                                queue.push_back(std::static_pointer_cast<EntityNode>(inhChild)->getName());
                            } else if (inhChild->getNodeType() == AST::String) {
                                queue.push_back(std::static_pointer_cast<ValueNode>(inhChild)->getStringValue());
                            }
                        }
                    }
                }
            }
        }
    }

    // Search all known types if not found yet
    if (!propDecl) {
        auto searchInTree = [&](ASTNode tree) -> std::shared_ptr<DeclarationNode> {
            if (!tree) return nullptr;
            for (const auto &node : tree->getChildren()) {
                if (node->getNodeType() == AST::Declaration) {
                    auto decl = std::static_pointer_cast<DeclarationNode>(node);
                    if (decl->getEntityType() == "type") {
                        auto found = findPropInDecl(decl);
                        if (found) {
                            declaredInType = decl->getName();
                            return found;
                        }
                    }
                }
            }
            return nullptr;
        };
        if (docTree) propDecl = searchInTree(docTree);
        if (!propDecl && importedTree) propDecl = searchInTree(importedTree);
        if (!propDecl && g_libraryRootTree) propDecl = searchInTree(g_libraryRootTree);
    }

    if (propDecl) {
        std::ostringstream md;
        md << "### Property: `" << propName << "`";
        if (!enclosingKind.empty()) {
            if (enclosingKind == "constant" && encInfo.isArray) {
                md << " *(on `constant array " << encInfo.name;
                if (!encInfo.arraySpec.empty()) md << "[" << encInfo.arraySpec << "]";
                md << "`)*";
            } else {
                md << " *(on `" << enclosingKind << "`";
                if (!declaredInType.empty() && declaredInType != enclosingKind) {
                    md << " via `" << declaredInType << "`";
                }
                md << ")*";
            }
        }
        md << "\n\n";

        ASTNode allowedVal = propDecl->getPropertyValue("allowedTypes");
        if (!allowedVal) allowedVal = propDecl->getPropertyValue("types");
        if (!allowedVal) allowedVal = propDecl->getPropertyValue("type");
        if (allowedVal) {
            std::string typesStr = formatAllowedTypes(allowedVal);
            if (!typesStr.empty()) {
                md << "- **Allowed Types**: `" << typesStr << "`\n";
            }
        }

        ASTNode reqVal = propDecl->getPropertyValue("required");
        if (reqVal) {
            std::string reqStr = reqVal->toText(0, 0, false);
            for (char &c : reqStr) c = tolower(c);
            bool isReq = (reqStr.find("on") != std::string::npos || reqStr.find("true") != std::string::npos);
            md << "- **Required**: `" << (isReq ? "on (true)" : "off (false)") << "`\n";
        }

        ASTNode defVal = propDecl->getPropertyValue("default");
        if (defVal && defVal->getNodeType() != AST::None) {
            std::string defStr = defVal->toText(0, 0, false);
            md << "- **Default**: `" << defStr << "`\n";
        }

        std::string pMeta = extractMetaDoc(propDecl);
        if (!pMeta.empty()) {
            md << "\n---\n*" << pMeta << "*\n";
        }

        if (!propDecl->getFilename().empty()) {
            std::error_code ec;
            std::filesystem::path p = std::filesystem::absolute(propDecl->getFilename(), ec);
            if (ec) p = std::filesystem::path(propDecl->getFilename());
            std::string linkPath = p.generic_string();
            int pLine = propDecl->getLine();
            md << "\n---\n\xF0\x9F\x93\x8D" " **Declared in**: [" << p.filename().string() << ":" << pLine << "](file:///" << linkPath << "#L" << pLine << ")";
            if (!declaredInType.empty()) {
                md << " (type `" << declaredInType << "`)";
            }
            md << "\n";
        }
        return md.str();
    }

    // Built-in properties fallback with Allowed Types information
    if (propName == "type") return "### Property: `type`\n\n- **Allowed Types**: `_DataType, _TypeClass`\n\nSpecifies the data type or class constraint of this property or signal.";
    if (propName == "variants") return "### Property: `variants`\n\n- **Allowed Types**: `List of [_Any]`\n\nMutually exclusive variants available for this feature group.";
    if (propName == "name") return "### Property: `name`\n\n- **Allowed Types**: `_StringLiteral`\n\nIdentifier name of the entity or port.";
    if (propName == "entity") return "### Property: `entity`\n\n- **Allowed Types**: `_Entity`\n\nSpecifies the target entity or type referenced by an `alias` declaration.";
    if (propName == "default") return "### Property: `default`\n\n- **Allowed Types**: `_Any`\n\nDefault or initial value for this signal or property.";
    if (propName == "value") return "### Property: `value`\n\n- **Allowed Types**: `_StringLiteral, _IntLiteral, _RealLiteral, _SwitchLiteral, _Constant, _ResourceType, _NoneLiteral`\n\nCurrent or constant value of this entity.";
    if (propName == "domain") return "### Property: `domain`\n\n- **Allowed Types**: `_DomainDefinition`\n\nExecution domain coordinator governing rate and thread context.";
    if (propName == "rate") return "### Property: `rate`\n\n- **Allowed Types**: `_IntLiteral, _RealLiteral`\n\nProcessing rate (sampling frequency in Hz) for this block or domain.";
    if (propName == "meta") return "### Property: `meta`\n\n- **Allowed Types**: `_StringLiteral`\n\nDocumentation description string displayed on hover and in outline summaries.";
    if (propName == "ports") return "### Property: `ports`\n\n- **Allowed Types**: `List of [_Port]`\n\nList of input and output ports for this module or platform entity.";
    if (propName == "code") return "### Property: `code`\n\n- **Allowed Types**: `List of [Declaration, Stream]`\n\nUnified callable body combining internal entity declarations and stream pipelines.";
    if (propName == "entities") return "### Property: `entities`\n\n- **Allowed Types**: `List of [_Block]`\n\nInternal entity declarations contained within this callable (synonym for `blocks`).";
    if (propName == "until") return "### Property: `until`\n\n- **Allowed Types**: `_Switch, _Signal`\n\nTermination switch or condition signal for short-circuit loop execution.";
    if (propName == "maxIterations") return "### Property: `maxIterations`\n\n- **Allowed Types**: `_IntLiteral`\n\nMaximum iteration limit for loop execution.";
    if (propName == "iterator") return "### Property: `iterator`\n\n- **Allowed Types**: `_Signal`\n\nInternal iterator variable signal for loop execution.";
    if (propName == "properties") return "### Property: `properties`\n\n- **Allowed Types**: `List of [typeProperty]`\n\nList of typed schema properties defined on this type.";
    if (propName == "blocks") return "### Property: `blocks`\n\n- **Allowed Types**: `List of [_Block]`\n\nChild blocks or entities contained within this block.";
    if (propName == "inputs") return "### Property: `inputs`\n\n- **Allowed Types**: `List of [Port]`\n\nInput signal ports or connections.";
    if (propName == "outputs") return "### Property: `outputs`\n\n- **Allowed Types**: `List of [Port]`\n\nOutput signal ports or connections.";
    if (propName == "guard") return "### Property: `guard`\n\n- **Allowed Types**: `_Switch`\n\nBoolean condition guard that must evaluate to `on` / `true` for a transition to fire.";
    if (propName == "targetState") return "### Property: `targetState`\n\n- **Allowed Types**: `_State`\n\nDestination state activated by this transition.";

    return "### Property: `" + propName + "`\n\nConfiguration property for the enclosing declaration.";
}

void handleHover(const std::string &id, const std::string &uri, int line, int character) {
    auto it = openDocuments.find(uri);
    std::string hoverText = "";

    if (it != openDocuments.end() && !isPositionInStringOrComment(it->second.text, line, character)) {
        TokenAtPosition tokenInfo = getTokenAtPosition(it->second.text, line, character);
        std::string token = tokenInfo.token;
        if (!token.empty()) {
            ScopeStack scopeStack;
            if (it->second.tree) {
                scopeStack = buildScopeStackForPosition(it->second.tree, line + 1, it->second.importedTree);
            }

            if (tokenInfo.precededByDot && !tokenInfo.dotTargetEntity.empty()) {
                auto entDecl = findSymbolOrType(tokenInfo.dotTargetEntity, scopeStack, it->second.tree, it->second.importedTree);
                std::string entType = entDecl ? entDecl->getEntityType() : "";
                if (entDecl) {
                    auto typeVal = entDecl->getPropertyValue("type");
                    if (typeVal && typeVal->getNodeType() == AST::String) {
                        entType = std::static_pointer_cast<ValueNode>(typeVal)->getStringValue();
                    }
                }
                if (!entType.empty()) {
                    hoverText = renderPropertyHover(token, entType, scopeStack, it->second.tree, it->second.importedTree, uri);
                }
                if (hoverText.empty()) {
                    hoverText = renderPropertyHover(token, tokenInfo.dotTargetEntity, scopeStack, it->second.tree, it->second.importedTree, uri);
                }
            } else if (tokenInfo.precededByDoubleColon && !tokenInfo.nsTargetEntity.empty()) {
                auto symDecl = findSymbolOrType(token, scopeStack, it->second.tree, it->second.importedTree);
                if (symDecl) {
                    std::ostringstream md;
                    md << "**" << symDecl->getEntityType() << "**: `" << tokenInfo.nsTargetEntity << "::" << token << "`\n\n";
                    std::string meta = extractMetaDoc(symDecl);
                    if (!meta.empty()) md << "*" << meta << "*\n\n";
                    hoverText = md.str();
                } else {
                    if (it->second.tree) {
                        for (const auto &child : it->second.tree->getChildren()) {
                            auto d = std::dynamic_pointer_cast<DeclarationNode>(child);
                            if (d && d->getName() == tokenInfo.nsTargetEntity && d->getEntityType() == "feature") {
                                hoverText = "**Variant**: `" + tokenInfo.nsTargetEntity + "::" + token + "`\n\nVariant of feature `" + tokenInfo.nsTargetEntity + "`";
                                break;
                            }
                        }
                    }
                }
            } else if (tokenInfo.followedByDoubleColon) {
                bool isFeature = false;
                if (it->second.tree) {
                    for (const auto &child : it->second.tree->getChildren()) {
                        auto d = std::dynamic_pointer_cast<DeclarationNode>(child);
                        if (d && d->getName() == token && d->getEntityType() == "feature") {
                            isFeature = true;
                            std::ostringstream md;
                            md << "**Feature**: `" << token << "`\n\n";
                            std::string meta = extractMetaDoc(d);
                            if (!meta.empty()) md << "*" << meta << "*\n\n";
                            hoverText = md.str();
                            break;
                        }
                    }
                }
                if (!isFeature) {
                    hoverText = "**Namespace / Module**: `" + token + "`";
                }
            } else if (tokenInfo.followedByColon) {
                // Property key resolution (AGENTS.md Rule 5)
                EnclosingDeclarationInfo encInfo = getEnclosingDeclarationInfo(it->second.text, line, character, it->second.tree);
                if (encInfo.isFunctionCall && !encInfo.functionName.empty()) {
                    auto funcDecl = findSymbolOrType(encInfo.functionName, scopeStack, it->second.tree, it->second.importedTree);
                    std::shared_ptr<DeclarationNode> foundPort = nullptr;
                    if (funcDecl) {
                        auto portsVal = funcDecl->getPropertyValue("ports");
                        if (portsVal && portsVal->getNodeType() == AST::List) {
                            for (const auto &pChild : portsVal->getChildren()) {
                                if (pChild->getNodeType() == AST::Declaration) {
                                    auto p = std::static_pointer_cast<DeclarationNode>(pChild);
                                    std::string pName = p->getName();
                                    ASTNode nVal = p->getPropertyValue("name");
                                    if (nVal && nVal->getNodeType() == AST::String) {
                                        pName = std::static_pointer_cast<ValueNode>(nVal)->getStringValue();
                                    }
                                    if (pName == token) {
                                        foundPort = p;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (foundPort) {
                        std::ostringstream md;
                        md << "**Parameter**: `" << token << "` *(for `" << encInfo.functionName << "`)*\n\n";
                        ASTNode pType = foundPort->getPropertyValue("allowedTypes");
                        if (!pType) pType = foundPort->getPropertyValue("types");
                        if (!pType) pType = foundPort->getPropertyValue("type");
                        if (pType) {
                            std::string tStr = formatAllowedTypes(pType);
                            if (!tStr.empty()) md << "- **Allowed Types**: `" << tStr << "`\n";
                        }
                        ASTNode reqVal = foundPort->getPropertyValue("required");
                        if (reqVal) {
                            std::string reqStr = reqVal->toText(0, 0, false);
                            for (char &c : reqStr) c = tolower(c);
                            bool isReq = (reqStr.find("on") != std::string::npos || reqStr.find("true") != std::string::npos);
                            md << "- **Required**: `" << (isReq ? "on (true)" : "off (false)") << "`\n";
                        }
                        ASTNode defVal = foundPort->getPropertyValue("default");
                        if (defVal && defVal->getNodeType() != AST::None) {
                            md << "- **Default**: `" << defVal->toText(0, 0, false) << "`\n";
                        }
                        std::string pMeta = extractMetaDoc(foundPort);
                        if (!pMeta.empty()) md << "\n---\n*" << pMeta << "*\n";
                        if (!foundPort->getFilename().empty()) {
                            std::error_code ec;
                            std::filesystem::path p = std::filesystem::absolute(foundPort->getFilename(), ec);
                            if (ec) p = std::filesystem::path(foundPort->getFilename());
                            md << "\n---\n\xF0\x9F\x93\x8D" " **Declared in**: [" << p.filename().string() << ":" << foundPort->getLine() << "](file:///" << p.generic_string() << "#L" << foundPort->getLine() << ")\n";
                        }
                        hoverText = md.str();
                    } else {
                        hoverText = renderPropertyHover(token, encInfo.kind, scopeStack, it->second.tree, it->second.importedTree, uri, encInfo);
                    }
                } else {
                    hoverText = renderPropertyHover(token, encInfo.kind, scopeStack, it->second.tree, it->second.importedTree, uri, encInfo);
                }
            } else {
                std::shared_ptr<DeclarationNode> decl = findSymbolOrType(token, scopeStack, it->second.tree, it->second.importedTree);
                std::shared_ptr<DeclarationNode> portForBlock = nullptr;
                if (it->second.tree) {
                    portForBlock = findPortForBlockInScopeStack(scopeStack, it->second.tree, token);
                }

                if (decl) {
                    hoverText = renderDeclarationHover(decl, token, uri);
                } else if (portForBlock) {
                    std::ostringstream md;
                    md << "```stride\nsignal / field " << token << "\n```\n";
                    md << "- **Associated Port**: `" << portForBlock->getName() << "` (`" << portForBlock->getEntityType() << "`)\n";
                    std::string portMeta = extractMetaDoc(portForBlock);
                    if (!portMeta.empty()) {
                        md << "\n---\n*" << portMeta << "*\n\n";
                    }
                    hoverText = md.str();
                } else {
                    // Fallback to purely syntactic keywords and literals not defined as schema types
                    if (token == "in") {
                        hoverText = "### Keyword: `in`\n\nSpecifies the iteration domain or range in generator array declarations (e.g. `[Index in 0:8]`).";
                    } else if (token == "on") {
                        hoverText = "### Literal: `on`\n\nBoolean / switch state representing active, true, or enabled.";
                    } else if (token == "off") {
                        hoverText = "### Literal: `off`\n\nBoolean / switch state representing inactive, false, or disabled.";
                    } else if (token == "none") {
                        hoverText = "### Literal: `none`\n\nLiteral representing an unassigned or absent value.";
                    } else if (token == "import") {
                        hoverText = "### Keyword: `import`\n\nImports declarations from a Stride module or standard library file.";
                    } else if (token == "use") {
                        hoverText = "### Keyword: `use`\n\nImports definitions with optional aliasing (e.g. `use Math as M`).";
                    } else if (token == "as") {
                        hoverText = "### Keyword: `as`\n\nSpecifies a namespace alias for an imported module.";
                    } else if (token == "feature") {
                        hoverText = "### Keyword: `feature`\n\nDeclares a configurable feature toggle or feature group with optional variants.";
                    } else if (token == "@with" || token == "with") {
                        hoverText = "### Directive: `@with`\n\nConditionally includes a declaration, block, stream, or property value based on a boolean feature expression (e.g. `@with(FeatureA && !FeatureB)`).";
                    } else if (token == "@force" || token == "force") {
                        hoverText = "### Directive: `@force`\n\nForces a specific feature variant to be selected.";
                    }
                }
            }
        }
    }


    std::ostringstream json;
    json << "{\"jsonrpc\":\"2.0\",\"id\":" << id << ",\"result\":";
    if (hoverText.empty()) {
        json << "null";
    } else {
        json << "{\"contents\":{\"kind\":\"markdown\",\"value\":\"" << escapeJson(hoverText) << "\"}}";
    }
    json << "}";
    sendLspResponse(json.str());
}

std::string renderDocumentSymbol(ASTNode node) {
    if (!node) return "";
    auto decl = std::dynamic_pointer_cast<DeclarationNode>(node);
    if (!decl || decl->getName().empty()) return "";

    std::string declName = decl->getName();
    std::string type = decl->getEntityType();

    bool isAnon = false;
    if (declName.rfind("___Anonymous___", 0) == 0 ||
        declName.rfind("__Anonymous__", 0) == 0 ||
        declName.rfind("___anonymous___", 0) == 0 ||
        declName.find("Anonymous") != std::string::npos ||
        decl->getCompilerProperty("anonymous") != nullptr) {
        isAnon = true;
    }

    std::string innerName = "";
    if (isAnon) {
        ASTNode nameProp = decl->getPropertyValue("name");
        if (nameProp && nameProp->getNodeType() == AST::String) {
            innerName = std::static_pointer_cast<ValueNode>(nameProp)->getStringValue();
        }
        if (innerName.empty()) {
            ASTNode labelProp = decl->getPropertyValue("label");
            if (labelProp && labelProp->getNodeType() == AST::String) {
                innerName = std::static_pointer_cast<ValueNode>(labelProp)->getStringValue();
            }
        }
    }

    std::string genSpec = "";
    auto genVar = decl->getCompilerProperty("_generatorVar");
    auto genRange = decl->getCompilerProperty("_generatorRange");
    if (genVar && genRange) {
        std::string v = genVar->toText(0, 0, false);
        std::string r = genRange->toText(0, 0, false);
        for (char &c : v) { if (c == '\n' || c == '\r') c = ' '; }
        for (char &c : r) { if (c == '\n' || c == '\r') c = ' '; }
        genSpec = v + " in " + r;
    }

    bool isArray = (decl->getNodeType() == AST::ArrayDeclaration);
    std::string arrayDims = isArray ? formatArrayDims(decl->getArrayIndex()) : "";

    int symbolKind = 13; // Variable default
    std::string displayName;
    std::string detail = type;

    if (isAnon) {
        // Enclose type name with angle brackets to distinguish anonymous declarations
        displayName = "<" + type + ">";
        if (!innerName.empty()) {
            displayName += " \"" + innerName + "\"";
        } else if (!genSpec.empty()) {
            displayName += " [" + genSpec + "]";
        }
        detail = type + " (anonymous)";
        // Use SymbolKind.Operator (25) to provide a distinct symbol and color in VS Code's Outline
        symbolKind = 25;
    } else {
        if (type == "constant" && isArray) {
            displayName = declName + arrayDims;
            detail = "constant array " + arrayDims;
            symbolKind = 18; // SymbolKind.Array (18)
        } else if (isArray) {
            displayName = declName + arrayDims;
            detail = type + " array " + arrayDims;
            symbolKind = 18; // SymbolKind.Array (18)
        } else {
            displayName = declName;
            if (type == "constant") {
                symbolKind = 14; // SymbolKind.Constant (14)
            } else if (type == "module" || type == "reaction" || type == "loop") {
                symbolKind = 6; // Method / Function
            } else if (type == "state" || type == "transition") {
                symbolKind = 23; // Struct
            } else if (type == "_domainDefinition" || type == "gameDefinition" || type == "domainDeclaration" || type == "type") {
                symbolKind = 5; // Class
            } else if (type == "feature") {
                symbolKind = 11; // Interface (11)
            } else if (type == "typeProperty" || type == "property") {
                symbolKind = 7; // Property
            } else if (type.find("Port") != std::string::npos || type == "port") {
                symbolKind = 11; // Interface
            } else if (type == "signal" || type == "switch" || type == "trigger") {
                symbolKind = 13; // Variable
            }
            if (!genSpec.empty()) {
                detail = type + " [" + genSpec + "]";
            }
        }
    }

    int startLine = (decl->getLine() > 0) ? (decl->getLine() - 1) : 0;
    int endLine = startLine;

    std::vector<std::string> childSymbolsJson;
    std::unordered_set<const void *> visited;
    visited.insert(node.get());
    std::function<void(ASTNode)> findChildren = [&](ASTNode cur) {
        if (!cur) return;
        for (const auto &child : cur->getChildren()) {
            if (!child || !visited.insert(child.get()).second) continue;
            auto childDecl = std::dynamic_pointer_cast<DeclarationNode>(child);
            if (childDecl && !childDecl->getName().empty()) {
                int cLine = (childDecl->getLine() > 0) ? (childDecl->getLine() - 1) : 0;
                if (cLine > endLine) endLine = cLine;
                std::string rendered = renderDocumentSymbol(child);
                if (!rendered.empty()) {
                    childSymbolsJson.push_back(rendered);
                }
            } else {
                findChildren(child);
            }
        }
    };
    findChildren(node);

    std::ostringstream s;
    s << "{";
    s << "\"name\":\"" << escapeJson(displayName) << "\",";
    s << "\"detail\":\"" << escapeJson(detail) << "\",";
    s << "\"kind\":" << symbolKind << ",";
    s << "\"range\":{\"start\":{\"line\":" << startLine << ",\"character\":0},\"end\":{\"line\":" << endLine << ",\"character\":100}},";
    s << "\"selectionRange\":{\"start\":{\"line\":" << startLine << ",\"character\":0},\"end\":{\"line\":" << startLine << ",\"character\":100}}";
    if (!childSymbolsJson.empty()) {
        s << ",\"children\":[";
        for (size_t i = 0; i < childSymbolsJson.size(); i++) {
            if (i > 0) s << ",";
            s << childSymbolsJson[i];
        }
        s << "]";
    }
    s << "}";
    return s.str();
}

void handleDocumentSymbols(const std::string &id, const std::string &uri) {
    auto it = openDocuments.find(uri);
    std::vector<std::string> symbols;
    if (it != openDocuments.end() && it->second.tree) {
        for (const auto &child : it->second.tree->getChildren()) {
            auto decl = std::dynamic_pointer_cast<DeclarationNode>(child);
            if (decl && !decl->getName().empty()) {
                std::string rendered = renderDocumentSymbol(decl);
                if (!rendered.empty()) symbols.push_back(rendered);
            }
        }
    }

    std::ostringstream json;
    json << "{\"jsonrpc\":\"2.0\",\"id\":" << id << ",\"result\":[";
    for (size_t i = 0; i < symbols.size(); i++) {
        if (i > 0) json << ",";
        json << symbols[i];
    }
    json << "]}";
    sendLspResponse(json.str());
}

void handleCompletion(const std::string &id, const std::string &uri = "", int line = 0, int character = 0) {
    struct CompItem {
        std::string label;
        int kind;
        std::string detail;
        std::string doc;
        std::string insertText;
        int insertTextFormat = 1;
    };
    std::vector<CompItem> items;
    std::unordered_set<std::string> seen;

    auto addItem = [&](const std::string &label, int kind, const std::string &detail = "", const std::string &doc = "", const std::string &insertText = "", int insertTextFormat = 1) {
        if (label.empty()) return;
        std::string key = label + "#" + std::to_string(kind);
        if (seen.count(key)) return;
        seen.insert(key);
        items.push_back({label, kind, detail, doc, insertText, insertTextFormat});
    };

    auto sendItems = [&]() {
        std::ostringstream json;
        json << "{\"jsonrpc\":\"2.0\",\"id\":" << id << ",\"result\":{\"isIncomplete\":false,\"items\":[";
        for (size_t i = 0; i < items.size(); i++) {
            if (i > 0) json << ",";
            const auto &item = items[i];
            json << "{\"label\":\"" << escapeJson(item.label) << "\",\"kind\":" << item.kind;
            if (!item.detail.empty()) {
                json << ",\"detail\":\"" << escapeJson(item.detail) << "\"";
            }
            if (!item.doc.empty()) {
                json << ",\"documentation\":{\"kind\":\"markdown\",\"value\":\"" << escapeJson(item.doc) << "\"}";
            }
            if (!item.insertText.empty()) {
                json << ",\"insertText\":\"" << escapeJson(item.insertText) << "\"";
                json << ",\"insertTextFormat\":" << item.insertTextFormat;
            }
            json << "}";
        }
        json << "]}}";
        sendLspResponse(json.str());
    };

    std::string linePrefix = "";
    auto itDoc = openDocuments.find(uri);
    if (itDoc != openDocuments.end()) {
        std::istringstream iss(itDoc->second.text);
        std::string curLine;
        int curLineIdx = 0;
        while (std::getline(iss, curLine)) {
            if (curLineIdx == line) {
                if (!curLine.empty() && curLine.back() == '\r') curLine.pop_back();
                if (character >= 0 && character <= (int)curLine.size()) {
                    linePrefix = curLine.substr(0, character);
                } else {
                    linePrefix = curLine;
                }
                break;
            }
            curLineIdx++;
        }
    }

    // 1. Check Import / Use completion
    std::regex importRegex(R"(^\s*(?:import|use)\s+(?:(["'])([^"']*)|([_a-zA-Z0-9./\\]*))$)", std::regex::icase);
    std::smatch importMatch;
    if (!linePrefix.empty() && linePrefix.find('#') == std::string::npos && std::regex_search(linePrefix, importMatch, importRegex)) {
        std::string currentPath = uriToPath(uri);
        std::filesystem::path curDir = std::filesystem::path(currentPath).parent_path();
        
        if (!curDir.empty() && std::filesystem::exists(curDir)) {
            for (const auto &entry : std::filesystem::directory_iterator(curDir)) {
                if (entry.is_regular_file() && entry.path().extension() == ".stride") {
                    addItem(entry.path().stem().string(), 17, "Local Module");
                } else if (entry.is_directory()) {
                    std::string dName = entry.path().filename().string();
                    if (dName != ".git" && dName != "build" && dName != "out") {
                        for (const auto &sub : std::filesystem::directory_iterator(entry.path())) {
                            if (sub.is_regular_file() && sub.path().extension() == ".stride") {
                                addItem(dName + "/" + sub.path().stem().string(), 17, "Local Subdirectory Module");
                            }
                        }
                    }
                }
            }
        }
        
        std::string sRoot = findStrideRoot(uri);
        if (!sRoot.empty()) {
            std::vector<std::filesystem::path> libDirs = {
                std::filesystem::path(sRoot),
                std::filesystem::path(sRoot) / "library" / "1.0"
            };
            for (const auto &ld : libDirs) {
                if (std::filesystem::exists(ld)) {
                    for (const auto &entry : std::filesystem::recursive_directory_iterator(ld)) {
                        if (entry.is_regular_file() && entry.path().extension() == ".stride") {
                            addItem(entry.path().stem().string(), 9, "Standard Library Module");
                            std::error_code ec;
                            auto rel = std::filesystem::relative(entry.path(), ld, ec);
                            if (!ec && rel.string().find(std::filesystem::path::preferred_separator) != std::string::npos) {
                                std::string relStr = rel.generic_string();
                                if (relStr.size() > 7 && relStr.rfind(".stride") == relStr.size() - 7) {
                                    relStr = relStr.substr(0, relStr.size() - 7);
                                }
                                addItem(relStr, 9, "Standard Library Package");
                            }
                        }
                    }
                }
            }
        }
        
        for (const auto &p : {"DesktopAudio", "RtAudio", "PufferFish", "Gamma"}) {
            addItem(p, 9, "Stride Platform Framework");
        }
        
        sendItems();
        return;
    }

    // 2. Check Namespace completion (e.g. Ns::, G::)
    std::regex nsRegex(R"(([_a-zA-Z0-9]+)::\s*([_a-zA-Z0-9]*)$)");
    std::smatch nsMatch;
    if (!linePrefix.empty() && std::regex_search(linePrefix, nsMatch, nsRegex)) {
        std::string nsName = nsMatch[1].str();
        std::string targetImport = "";
        if (itDoc != openDocuments.end() && itDoc->second.tree) {
            for (const auto &child : itDoc->second.tree->getChildren()) {
                if (child->getNodeType() == AST::Import) {
                    auto imp = std::static_pointer_cast<ImportNode>(child);
                    if (imp->importAlias() == nsName || imp->importName() == nsName) {
                        targetImport = importRelativePath(imp);
                        break;
                    }
                }
            }
        }
        if (targetImport.empty()) targetImport = nsName;

        std::vector<std::filesystem::path> candDirs = getImportSearchDirs(
            uri, itDoc != openDocuments.end() ? itDoc->second.tree : nullptr);

        std::vector<std::filesystem::path> targetFiles;
        for (const auto &d : candDirs) {
            std::filesystem::path cand = d / (targetImport + ".stride");
            if (std::filesystem::exists(cand) && std::filesystem::is_regular_file(cand)) {
                targetFiles.push_back(cand);
            }
            std::filesystem::path candDir = d / targetImport;
            if (std::filesystem::exists(candDir) && std::filesystem::is_directory(candDir)) {
                for (const auto &entry : std::filesystem::directory_iterator(candDir)) {
                    if (entry.is_regular_file() && entry.path().extension() == ".stride") {
                        targetFiles.push_back(entry.path());
                    }
                }
            }
        }

        for (const auto &tf : targetFiles) {
            ASTNode impTree = parseImportFile(tf);
            if (impTree) {
                for (const auto &child : impTree->getChildren()) {
                    auto decl = std::dynamic_pointer_cast<DeclarationNode>(child);
                    if (decl && !decl->getName().empty()) {
                        std::string dName = decl->getName();
                        std::string ent = decl->getEntityType();
                        int k = 6;
                        if (ent == "module" || ent == "reaction" || ent == "loop") k = 3;
                        else if (ent == "constant") k = 21;
                        else if (ent == "state" || ent == "transition") k = 22;
                        else if (ent == "type" || ent == "_domainDefinition") k = 7;
                        addItem(dName, k, ent + " (" + tf.filename().string() + ")", extractMetaDoc(decl));
                    }
                }
            }
        }

        if (itDoc != openDocuments.end() && itDoc->second.tree) {
            for (const auto &child : itDoc->second.tree->getChildren()) {
                auto decl = std::dynamic_pointer_cast<DeclarationNode>(child);
                if (decl && decl->getName() == nsName && decl->getEntityType() == "feature") {
                    auto varVal = decl->getPropertyValue("variants");
                    if (varVal) {
                        for (const auto &vChild : varVal->getChildren()) {
                            auto vDecl = std::dynamic_pointer_cast<DeclarationNode>(vChild);
                            if (vDecl && !vDecl->getName().empty()) {
                                addItem(vDecl->getName(), 20, "Variant of " + nsName, extractMetaDoc(vDecl));
                            } else {
                                auto valNode = std::dynamic_pointer_cast<ValueNode>(vChild);
                                if (valNode && valNode->getNodeType() == AST::String) {
                                    addItem(valNode->getStringValue(), 20, "Variant of " + nsName);
                                }
                            }
                        }
                    }
                }
            }
        }

        sendItems();
        return;
    }

    // 1. Built-in keywords, types, and properties
    static const struct { const char *name; int kind; const char *detail; } builtins[] = {
        {"_domainDefinition", 7, "Domain Definition"},
        {"gameDefinition", 7, "Game Definition"},
        {"domainDeclaration", 7, "Domain Declaration"},
        {"module", 3, "Module"},
        {"reaction", 3, "Reactive Function"},
        {"loop", 3, "Loop Function"},
        {"state", 22, "State Machine State"},
        {"transition", 22, "State Machine Transition"},
        {"platformModule", 7, "Platform Module"},
        {"platformFunction", 3, "Platform Function"},
        {"type", 7, "Schema Type Definition"},
        {"typeProperty", 10, "Schema Property"},
        {"signal", 6, "Signal Declaration"},
        {"switch", 6, "Switch / Boolean Signal"},
        {"trigger", 6, "Trigger / Event Signal"},
        {"constant", 21, "Constant Declaration"},
        {"mainInputPort", 8, "Main Input Port"},
        {"mainOutputPort", 8, "Main Output Port"},
        {"propertyInputPort", 8, "Property Input Port"},
        {"propertyOutputPort", 8, "Property Output Port"},
        {"port", 8, "Port Declaration"},
        {"alias", 7, "Type / Entity Alias"},
        {"feature", 7, "Feature Declaration"},
        {"@with", 14, "Conditional Feature Inclusion"},
        {"@force", 14, "Force Feature Variant Directive"},
        {"import", 14, "Import Directive"},
        {"use", 14, "Use Directive"},
        {"as", 14, "Namespace Alias Keyword"},
        {"version", 14, "Version Directive"},
        {"streamRate", 14, "Stream Rate Directive"},
        {"in", 14, "Iteration Keyword"},
        {"on", 14, "Boolean True / Active Literal"},
        {"off", 14, "Boolean False / Inactive Literal"},
        {"none", 14, "None Literal"},
        {"Int", 7, "Signed Integer"},
        {"UInt", 7, "Unsigned Integer"},
        {"Real", 7, "Floating Point Number"},
        {"Size", 7, "Unsigned Integer Size/Count"},
        {"Int8", 7, "8-bit Signed Integer"},
        {"Int16", 7, "16-bit Signed Integer"},
        {"Int32", 7, "32-bit Signed Integer"},
        {"Int64", 7, "64-bit Signed Integer"},
        {"UInt8", 7, "8-bit Unsigned Integer"},
        {"UInt16", 7, "16-bit Unsigned Integer"},
        {"UInt32", 7, "32-bit Unsigned Integer"},
        {"UInt64", 7, "64-bit Unsigned Integer"},
        {"Float32", 7, "32-bit Single Precision Float"},
        {"Float64", 7, "64-bit Double Precision Float"},
        {"Switch", 7, "Boolean Switch Type"},
        {"String", 7, "String Text Type"},
        {"_NumericTypes", 7, "Type Class: Any Numeric Type"},
        {"_IntegerTypes", 7, "Type Class: Any Integer Type"},
        {"_FloatTypes", 7, "Type Class: Any Float Type"},
        {"_DataTypes", 7, "Type Class: All Data Types"},
        {"default:", 10, "Property: default initial value"},
        {"variants:", 10, "Property: feature variants"},
        {"reset:", 10, "Property: reset behaviour"},
        {"domain:", 10, "Property: domain coordinator"},
        {"type:", 10, "Property: data or schema type"},
        {"rate:", 10, "Property: sampling frequency (Hz)"},
        {"meta:", 10, "Property: documentation description"},
        {"framework:", 10, "Property: target platform framework"},
        {"inputs:", 10, "Property: input signal ports"},
        {"outputs:", 10, "Property: output signal ports"},
        {"states:", 10, "Property: state machine states"},
        {"transitions:", 10, "Property: state transitions"},
        {"guard:", 10, "Property: boolean condition guard"},
        {"targetState:", 10, "Property: destination state"},
        {"blocks:", 10, "Property: inner blocks / declarations"},
        {"ports:", 10, "Property: module ports"},
        {"entities:", 10, "Property: inner entity declarations"},
        {"streams:", 10, "Property: stream connections and pipelines"},
        {"terminateWhen:", 10, "Property: loop termination condition"}
    };
    for (const auto &b : builtins) {
        addItem(b.name, b.kind, b.detail);
    }

    static const std::string moduleSnippet =
        "module ${1:MyModule} {\n"
        "\tports: [\n"
        "\t\tmainInputPort ${2:InputPort} {\n"
        "\t\t\tentity: ${3:Input}\n"
        "\t\t},\n"
        "\t\tmainOutputPort ${4:OutputPort} {\n"
        "\t\t\tentity: ${5:Output}\n"
        "\t\t}\n"
        "\t]\n"
        "\tentities: [\n"
        "\t\tsignal ${3:Input} { type: Real }\n"
        "\t\tsignal ${5:Output} { type: Real }\n"
        "\t]\n"
        "\tstreams: [\n"
        "\t\t${3:Input} >> ${5:Output};\n"
        "\t]\n"
        "\tmeta: \"${6:Module description}\"\n"
        "}\n$0";

    static const std::string reactionSnippet =
        "reaction ${1:MyReaction} {\n"
        "\tports: [\n"
        "\t\tpropertyInputPort ${2:TriggerPort} {\n"
        "\t\t\tentity: ${3:Trigger}\n"
        "\t\t},\n"
        "\t\tmainInputPort ${4:InputPort} {\n"
        "\t\t\tentity: ${5:Input}\n"
        "\t\t},\n"
        "\t\tmainOutputPort ${6:OutputPort} {\n"
        "\t\t\tentity: ${7:Output}\n"
        "\t\t}\n"
        "\t]\n"
        "\tentities: [\n"
        "\t\tswitch ${3:Trigger} { default: off }\n"
        "\t\tsignal ${5:Input} { type: Real }\n"
        "\t\tsignal ${7:Output} { type: Real }\n"
        "\t]\n"
        "\tstreams: [\n"
        "\t\t${5:Input} >> ${7:Output};\n"
        "\t]\n"
        "\tmeta: \"${8:Reaction description}\"\n"
        "}\n$0";

    static const std::string loopSnippet =
        "loop ${1:MyLoop} {\n"
        "\tports: [\n"
        "\t\tmainInputPort ${2:InputPort} {\n"
        "\t\t\tentity: ${3:Input}\n"
        "\t\t},\n"
        "\t\tmainOutputPort ${4:OutputPort} {\n"
        "\t\t\tentity: ${5:Output}\n"
        "\t\t}\n"
        "\t]\n"
        "\tentities: [\n"
        "\t\tsignal ${3:Input} { type: Real }\n"
        "\t\tsignal ${5:Output} { default: 0.0, type: Real }\n"
        "\t\tsignal ${6:Index} { default: 0, type: Int }\n"
        "\t\tswitch ${7:Done} { default: off }\n"
        "\t]\n"
        "\tterminateWhen: ${7:Done}\n"
        "\tstreams: [\n"
        "\t\t${3:Input} + ${5:Output} >> ${5:Output};\n"
        "\t\t${6:Index} + 1 >> ${6:Index};\n"
        "\t\t[${6:Index}, ${8:10}] >> GreaterOrEqual() >> ${7:Done};\n"
        "\t]\n"
        "\tmeta: \"${9:Loop description}\"\n"
        "}\n$0";

    addItem("module", 15, "Module template (ports, entities, streams)", "Boilerplate template for a Stride module with ports, entities, and streams.", moduleSnippet, 2);
    addItem("module-template", 15, "Module template (ports, entities, streams)", "Boilerplate template for a Stride module with ports, entities, and streams.", moduleSnippet, 2);
    addItem("reaction", 15, "Reaction template (ports, entities, streams)", "Boilerplate template for a reactive Stride function triggered by an event switch.", reactionSnippet, 2);
    addItem("reaction-template", 15, "Reaction template (ports, entities, streams)", "Boilerplate template for a reactive Stride function triggered by an event switch.", reactionSnippet, 2);
    addItem("loop", 15, "Loop template (ports, entities, streams)", "Boilerplate template for a Stride loop function with termination condition.", loopSnippet, 2);
    addItem("loop-template", 15, "Loop template (ports, entities, streams)", "Boilerplate template for a Stride loop function with termination condition.", loopSnippet, 2);

    // 2. Add library members from g_library
    auto members = g_library.getLibraryMembers();
    for (const auto &pair : members) {
        for (const auto &node : pair.second) {
            auto decl = std::dynamic_pointer_cast<DeclarationNode>(node);
            if (decl && !decl->getName().empty()) {
                std::string meta = extractMetaDoc(decl);
                int k = 7;
                std::string ent = decl->getEntityType();
                if (ent == "module" || ent == "reaction" || ent == "loop") k = 3;
                else if (ent == "constant") k = 21;
                else if (ent == "signal" || ent == "switch" || ent == "trigger") k = 6;
                addItem(decl->getName(), k, ent + " (library: " + pair.first + ")", meta);
            }
        }
    }

    // 3. Add symbols from active document and imported trees
    auto it = openDocuments.find(uri);
    if (it != openDocuments.end()) {
        auto addTreeDecls = [&](ASTNode tree) {
            if (!tree) return;
            for (const auto &child : tree->getChildren()) {
                auto decl = std::dynamic_pointer_cast<DeclarationNode>(child);
                if (decl && !decl->getName().empty()) {
                    std::string dName = decl->getName();
                    std::string ent = decl->getEntityType();
                    if (dName.rfind("___Anonymous___", 0) != 0 && dName.find("Anonymous") == std::string::npos) {
                        int k = 6;
                        if (ent == "module" || ent == "reaction" || ent == "loop") k = 3;
                        else if (ent == "type" || ent == "_domainDefinition" || ent == "gameDefinition") k = 7;
                        else if (ent == "constant") k = 21;
                        addItem(dName, k, ent, extractMetaDoc(decl));
                    }
                    if (ent == "_domainDefinition" || ent == "gameDefinition" || ent == "domainDeclaration" || ent == "_domainDeclaration" || ent == "domainDefinition") {
                        for (const std::string &propName : {"inputs", "outputs"}) {
                            auto propVal = decl->getPropertyValue(propName);
                            if (propVal) {
                                for (const auto &c : propVal->getChildren()) {
                                    auto cDecl = std::dynamic_pointer_cast<DeclarationNode>(c);
                                    if (cDecl && !cDecl->getName().empty()) {
                                        addItem(cDecl->getName(), 6, cDecl->getEntityType() + " (" + dName + " " + propName + ")", extractMetaDoc(cDecl));
                                    }
                                }
                            }
                        }
                    }
                }
            }
        };
        addTreeDecls(it->second.tree);
        addTreeDecls(it->second.importedTree);
    }

    sendItems();
}

void handleDefinition(const std::string &id, const std::string &uri, int line, int character) {
    auto it = openDocuments.find(uri);
    std::string result = "null";

    if (it != openDocuments.end()) {
        std::string currentPath = uriToPath(uri);
        std::filesystem::path currentFilePath(currentPath);
        std::filesystem::path currentDir = currentFilePath.parent_path();

        std::string lineText = "";
        std::istringstream iss(it->second.text);
        std::string curL;
        int curLineIdx = 0;
        while (std::getline(iss, curL)) {
            if (curLineIdx == line) {
                lineText = curL;
                break;
            }
            curLineIdx++;
        }

        TokenAtPosition tokenInfo = getTokenAtPosition(it->second.text, line, character);
        std::string token = tokenInfo.token;
        if (!token.empty()) {
            if (tokenInfo.precededByDoubleColon && !tokenInfo.nsTargetEntity.empty()) {
                ScopeStack scopeStack = it->second.tree ? buildScopeStackForPosition(it->second.tree, line + 1, it->second.importedTree) : ScopeStack();
                std::shared_ptr<DeclarationNode> decl = nullptr;
                auto nsIt = it->second.importedByNs.find(tokenInfo.nsTargetEntity);
                if (nsIt != it->second.importedByNs.end() && nsIt->second) {
                    decl = ASTQuery::findDeclarationByName(token, {}, nsIt->second);
                    if (!decl) decl = ASTQuery::findTypeDeclarationByName(token, {}, nsIt->second);
                }
                if (!decl && it->second.tree) {
                    for (const auto &child : it->second.tree->getChildren()) {
                        if (child->getNodeType() == AST::Declaration) {
                            auto d = std::dynamic_pointer_cast<DeclarationNode>(child);
                            if (d && d->getName() == tokenInfo.nsTargetEntity && d->getEntityType() == "feature") {
                                decl = d;
                                break;
                            }
                        }
                    }
                }
                if (!decl) {
                    decl = findSymbolOrType(token, scopeStack, it->second.tree, it->second.importedTree);
                }
                if (decl) {
                    int declLine = (decl->getLine() > 0) ? (decl->getLine() - 1) : 0;
                    std::string targetUri = uri;
                    if (!decl->getFilename().empty()) {
                        std::string fn = decl->getFilename();
                        if (fn.rfind("file://", 0) != 0) {
                            std::error_code ec;
                            std::filesystem::path p = std::filesystem::absolute(fn, ec);
                            if (ec) p = std::filesystem::path(fn);
                            targetUri = "file:///" + p.generic_string();
                        } else {
                            targetUri = fn;
                        }
                    }
                    std::ostringstream r;
                    r << "{\"uri\":\"" << escapeJson(targetUri) << "\",\"range\":{\"start\":{\"line\":" << declLine << ",\"character\":0},\"end\":{\"line\":" << declLine << ",\"character\":100}}}";
                    result = r.str();
                }
            } else if (tokenInfo.followedByDoubleColon) {
                if (it->second.tree) {
                    for (const auto &child : it->second.tree->getChildren()) {
                        if (child->getNodeType() == AST::Import) {
                            auto imp = std::static_pointer_cast<ImportNode>(child);
                            if (imp->importAlias() == token || imp->importName() == token) {
                                int impLine = (imp->getLine() > 0) ? (imp->getLine() - 1) : 0;
                                std::ostringstream r;
                                r << "{\"uri\":\"" << escapeJson(uri) << "\",\"range\":{\"start\":{\"line\":" << impLine << ",\"character\":0},\"end\":{\"line\":" << impLine << ",\"character\":100}}}";
                                result = r.str();
                                break;
                            }
                        } else if (child->getNodeType() == AST::Declaration) {
                            auto d = std::dynamic_pointer_cast<DeclarationNode>(child);
                            if (d && d->getName() == token && d->getEntityType() == "feature") {
                                int fLine = (d->getLine() > 0) ? (d->getLine() - 1) : 0;
                                std::ostringstream r;
                                r << "{\"uri\":\"" << escapeJson(uri) << "\",\"range\":{\"start\":{\"line\":" << fLine << ",\"character\":0},\"end\":{\"line\":" << fLine << ",\"character\":100}}}";
                                result = r.str();
                                break;
                            }
                        }
                    }
                }
            }

            if (result == "null") {
                size_t impPos = lineText.find("import");
                if (impPos == std::string::npos) impPos = lineText.find("use");
                if (impPos != std::string::npos && token != "import" && token != "use" && token != "as" && token != "version") {
                    std::string sRoot = g_strideRoot.empty() ? findStrideRoot("") : g_strideRoot;
                    std::vector<std::filesystem::path> candidates = {
                        currentDir / (token + ".stride"),
                        currentDir / token,
                        currentDir / token / (token + ".stride")
                    };
                    for (const auto &d : getImportSearchDirs(uri, it->second.tree)) {
                        candidates.push_back(d / (token + ".stride"));
                    }
                    if (it->second.tree && lineText.find("use") != std::string::npos && !sRoot.empty()) {
                        for (const auto &child : it->second.tree->getChildren()) {
                            if (child && child->getNodeType() == AST::Platform) {
                                auto sys = std::static_pointer_cast<SystemNode>(child);
                                if (sys->platformName() == token) {
                                    std::string verStr = (sys->majorVersion() >= 0 && sys->minorVersion() >= 0)
                                        ? (std::to_string(sys->majorVersion()) + "." + std::to_string(sys->minorVersion()))
                                        : "1.0";
                                    candidates.push_back(std::filesystem::path(sRoot) / "frameworks" / token / verStr / "platformlib" / "Framework.stride");
                                }
                            }
                        }
                    }
                    for (const auto &cand : candidates) {
                        if (std::filesystem::exists(cand) && std::filesystem::is_regular_file(cand)) {
                            std::error_code ec;
                            std::filesystem::path absCand = std::filesystem::absolute(cand, ec);
                            if (ec) absCand = cand;
                            std::string targetUri = "file:///" + absCand.generic_string();
                            std::ostringstream r;
                            r << "{";
                            r << "\"uri\":\"" << escapeJson(targetUri) << "\",";
                            r << "\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":0}}";
                            r << "}";
                            result = r.str();
                            break;
                        }
                    }
                }
            }

            if (result == "null") {
                TokenAtPosition tokenInfo = getTokenAtPosition(it->second.text, line, character);
                ScopeStack scopeStack = it->second.tree ? buildScopeStackForPosition(it->second.tree, line + 1, it->second.importedTree) : ScopeStack();
                std::shared_ptr<DeclarationNode> decl = nullptr;
                if (tokenInfo.precededByDot && !tokenInfo.dotTargetEntity.empty()) {
                    auto entDecl = findSymbolOrType(tokenInfo.dotTargetEntity, scopeStack, it->second.tree, it->second.importedTree);
                    std::string entType = entDecl ? entDecl->getEntityType() : "";
                    if (entDecl) {
                        auto typeVal = entDecl->getPropertyValue("type");
                        if (typeVal && typeVal->getNodeType() == AST::String) {
                            entType = std::static_pointer_cast<ValueNode>(typeVal)->getStringValue();
                        }
                    }
                    auto targetType = findSymbolOrType(entType.empty() ? tokenInfo.dotTargetEntity : entType, scopeStack, it->second.tree, it->second.importedTree);
                    if (targetType) {
                        decl = findPropertyInDeclaration(targetType, token);
                    }
                }
                if (!decl) {
                    decl = findSymbolOrType(token, scopeStack, it->second.tree, it->second.importedTree);
                }
                if (decl) {
                    int declLine = (decl->getLine() > 0) ? (decl->getLine() - 1) : 0;
                    std::string targetUri = uri;
                    if (!decl->getFilename().empty()) {
                        std::string fn = decl->getFilename();
                        if (fn.rfind("file://", 0) != 0) {
                            std::error_code ec;
                            std::filesystem::path p = std::filesystem::absolute(fn, ec);
                            if (ec) p = std::filesystem::path(fn);
                            targetUri = "file:///" + p.generic_string();
                        } else {
                            targetUri = fn;
                        }
                    }
                    std::ostringstream r;
                    r << "{";
                    r << "\"uri\":\"" << escapeJson(targetUri) << "\",";
                    r << "\"range\":{\"start\":{\"line\":" << declLine << ",\"character\":0},\"end\":{\"line\":" << declLine << ",\"character\":100}}";
                    r << "}";
                    result = r.str();
                }
            }
        }
    }

    std::ostringstream json;
    json << "{\"jsonrpc\":\"2.0\",\"id\":" << id << ",\"result\":" << result << "}";
    sendLspResponse(json.str());
}

std::string unescapeJsonString(const std::string &input) {
    std::string unescaped = "";
    for (size_t i = 0; i < input.size(); i++) {
        if (input[i] == '\\' && i + 1 < input.size()) {
            char next = input[i + 1];
            if (next == 'n') { unescaped += '\n'; i++; continue; }
            if (next == 'r') { unescaped += '\r'; i++; continue; }
            if (next == 't') { unescaped += '\t'; i++; continue; }
            if (next == '"') { unescaped += '"'; i++; continue; }
            if (next == '\\') { unescaped += '\\'; i++; continue; }
            if (next == '/') { unescaped += '/'; i++; continue; }
            if (next == 'u' && i + 5 < input.size()) {
                std::string hexStr = input.substr(i + 2, 4);
                char *endPtr = nullptr;
                long code = std::strtol(hexStr.c_str(), &endPtr, 16);
                if (endPtr == hexStr.c_str() + 4) {
                    if (code <= 0x7F) {
                        unescaped += (char)code;
                    }
                    i += 5;
                    continue;
                }
            }
        }
        unescaped += input[i];
    }
    return unescaped;
}

std::string getJsonStringField(const std::string &json, const std::string &key) {
    std::string search = "\"" + key + "\":\"";
    size_t pos = json.find(search);
    if (pos == std::string::npos) {
        search = "\"" + key + "\": \"";
        pos = json.find(search);
    }
    if (pos == std::string::npos) return "";
    pos += search.length();

    size_t endPos = pos;
    while (endPos < json.size()) {
        if (json[endPos] == '"') {
            size_t backslashCount = 0;
            size_t b = endPos;
            while (b > pos && json[b - 1] == '\\') {
                backslashCount++;
                b--;
            }
            if (backslashCount % 2 == 0) {
                break;
            }
        }
        endPos++;
    }
    if (endPos >= json.size()) return "";
    return json.substr(pos, endPos - pos);
}

std::string getJsonId(const std::string &json) {
    size_t pos = json.find("\"id\":");
    if (pos == std::string::npos) return "null";
    pos += 5;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
    size_t endPos = pos;
    while (endPos < json.size() && json[endPos] != ',' && json[endPos] != '}' && json[endPos] != '\r' && json[endPos] != '\n') {
        endPos++;
    }
    return json.substr(pos, endPos - pos);
}

int getJsonIntField(const std::string &json, const std::string &key) {
    std::string search = "\"" + key + "\":";
    size_t pos = json.find(search);
    if (pos == std::string::npos) {
        search = "\"" + key + "\": ";
        pos = json.find(search);
    }
    if (pos == std::string::npos) return 0;
    pos += search.length();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
    return std::atoi(json.c_str() + pos);
}

} // anonymous namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    // Save true stdout streambuf for LSP JSON-RPC transmission
    g_realStdoutBuf = std::cout.rdbuf();

    // Redirect standard std::cout to std::cerr to prevent any library calls,
    // debug statements, or validator messages from corrupting the JSON-RPC pipe.
    std::cout.rdbuf(std::cerr.rdbuf());

    // Direct all Stride Logger output away from stdout
    Logger::setInfoOutput(&std::cerr);
    Logger::setErrorOutput(&std::cerr);
    Logger::setWarningOutput(&std::cerr);
    Logger::setDebugOutput(&std::cerr);

    std::string explicitRoot = "";
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--strideroot" && i + 1 < argc) {
            explicitRoot = argv[++i];
        } else if (arg.rfind("--strideroot=", 0) == 0) {
            explicitRoot = arg.substr(13);
        } else if (arg == "-I" && i + 1 < argc) {
            g_includePaths.push_back(argv[++i]);
        } else if (arg.rfind("-I", 0) == 0 && arg.size() > 2) {
            g_includePaths.push_back(arg.substr(2));
        }
    }

    initLibrary(explicitRoot);

    while (std::cin.good()) {
        std::string headerLine;
        int contentLength = 0;

        while (std::getline(std::cin, headerLine)) {
            if (!headerLine.empty() && headerLine.back() == '\r') {
                headerLine.pop_back();
            }
            if (headerLine.empty()) {
                break;
            }
            if (headerLine.rfind("Content-Length:", 0) == 0) {
                contentLength = std::atoi(headerLine.substr(15).c_str());
            }
        }

        if (contentLength <= 0) {
            continue;
        }

        std::vector<char> buffer(contentLength);
        std::cin.read(buffer.data(), contentLength);
        std::string message(buffer.data(), contentLength);

        std::string method = getJsonStringField(message, "method");
        std::string id = getJsonId(message);

        if (method == "initialize") {
            std::string initResponse =
                "{\"jsonrpc\":\"2.0\",\"id\":" + id +
                ",\"result\":{\"capabilities\":{"
                "\"textDocumentSync\":1,"
                "\"hoverProvider\":true,"
                "\"documentSymbolProvider\":true,"
                "\"completionProvider\":{\"triggerCharacters\":[\".\",\":\",\">\",\"@\",\"[\",\"/\",\"\\\\\",\"\\\"\",\"'\"]},"
                "\"definitionProvider\":true"
                "}}}";
            sendLspResponse(initResponse);
        } else if (method == "initialized") {
        } else if (method == "textDocument/didOpen") {
            std::string uri = getJsonStringField(message, "uri");
            std::string text = getJsonStringField(message, "text");
            DocumentState doc;
            doc.uri = uri;
            doc.text = unescapeJsonString(text);
            analyzeDocument(doc);
            openDocuments[uri] = doc;
        } else if (method == "textDocument/didChange") {
            std::string uri = getJsonStringField(message, "uri");
            std::string text = getJsonStringField(message, "text");
            DocumentState doc;
            doc.uri = uri;
            doc.text = unescapeJsonString(text);
            analyzeDocument(doc);
            openDocuments[uri] = doc;
        } else if (method == "textDocument/didSave") {
            std::string uri = getJsonStringField(message, "uri");
            auto it = openDocuments.find(uri);
            if (it != openDocuments.end()) {
                analyzeDocument(it->second);
            }
        } else if (method == "workspace/didChangeWatchedFiles") {
            // A .stride file changed on disk: open documents may import it. Their
            // imports are re-read by modification time, so analysing them again
            // picks the change up.
            for (auto &entry : openDocuments) {
                analyzeDocument(entry.second);
            }
        } else if (method == "textDocument/didClose") {
            std::string uri = getJsonStringField(message, "uri");
            openDocuments.erase(uri);
        } else if (method == "textDocument/hover") {
            std::string uri = getJsonStringField(message, "uri");
            int line = getJsonIntField(message, "line");
            int character = getJsonIntField(message, "character");
            handleHover(id, uri, line, character);
        } else if (method == "textDocument/documentSymbol") {
            std::string uri = getJsonStringField(message, "uri");
            handleDocumentSymbols(id, uri);
        } else if (method == "textDocument/completion") {
            std::string uri = getJsonStringField(message, "uri");
            int line = getJsonIntField(message, "line");
            int character = getJsonIntField(message, "character");
            handleCompletion(id, uri, line, character);
        } else if (method == "textDocument/definition") {
            std::string uri = getJsonStringField(message, "uri");
            int line = getJsonIntField(message, "line");
            int character = getJsonIntField(message, "character");
            handleDefinition(id, uri, line, character);
        } else if (method == "shutdown") {
            sendLspResponse("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":null}");
        } else if (method == "exit") {
            break;
        }
    }

    return 0;
}
