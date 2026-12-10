#include "ship/resource/ResourceManager.h"
#include "fast/ccm-texture-split.h"
#ifdef GHOSTSHIP_SWITCH_DEKO3D
#include "ship/resource/Fast3dResourceLoadScope.h"
#include "ship/utils/StrHash64.h"
#include "fast/resource/type/Light.h"
#include "fast/resource/type/Texture.h"
#endif
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include "ship/resource/File.h"
#include "ship/resource/archive/Archive.h"
#include <algorithm>
#include <cstdlib>
#include <thread>
#include <stdexcept>
#include "ship/utils/StringHelper.h"
#include "ship/utils/Utils.h"
#include "ship/config/ConsoleVariable.h"
#include "ship/security/Keystore.h"
#include "ship/thread/ThreadPool.h"

#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
#include "CcmBobombReadiness.h"
#include <filesystem>
#endif

namespace Ship {

#ifdef GHOSTSHIP_SWITCH_DEKO3D
template <typename Error>
static Fast::TextureSplitCache TextureCacheState(
        const std::variant<Error, std::shared_ptr<IResource>>& line) {
    using Cache = Fast::TextureSplitCache;
    const auto* error = std::get_if<Error>(&line);
    if (!error) {
        return Cache::Present;
    }
    if (*error == Error::NotCached) {
        return Cache::NotCached;
    }
    return *error == Error::NotFound ? Cache::NotFound : Cache::Other;
}
#endif

ResourceFilter::ResourceFilter(const std::list<std::string>& includeMasks, const std::list<std::string>& excludeMasks,
                               const uintptr_t owner, const std::shared_ptr<Archive> parent)
    : IncludeMasks(includeMasks), ExcludeMasks(excludeMasks), Owner(owner), Parent(parent) {
}

size_t ResourceIdentifier::GetHash() const {
    return mHash;
}

ResourceIdentifier::ResourceIdentifier(const std::string& path, const uintptr_t owner,
                                       const std::shared_ptr<Archive> parent)
    : Path(path), Owner(owner), Parent(parent) {
    mHash = CalculateHash();
}

ResourceIdentifier::ResourceIdentifier(std::string&& path, const uintptr_t owner, const std::shared_ptr<Archive> parent)
    : Path(std::move(path)), Owner(owner), Parent(parent) {
    mHash = CalculateHash();
}

bool ResourceIdentifier::operator==(const ResourceIdentifier& rhs) const {
    return Owner == rhs.Owner && Path == rhs.Path && Parent == rhs.Parent;
}

size_t ResourceIdentifier::CalculateHash() {
    size_t hash = Math::HashCombine(std::hash<std::string>{}(Path), std::hash<std::uintptr_t>{}(Owner));
    if (Parent != nullptr) {
        hash = Math::HashCombine(hash, std::hash<std::string>{}(Parent->GetPath()));
    }
    return hash;
}

size_t ResourceIdentifierHash::operator()(const ResourceIdentifier& rcd) const {
    return rcd.GetHash();
}

#ifdef GHOSTSHIP_SWITCH_DEKO3D
size_t ResourceIdentifierHash::operator()(const ResourceIdentifierLookup& lookup) const {
    // std::string_view and std::string hashes match for the same contents.
    size_t hash = Math::HashCombine(std::hash<std::string_view>{}(lookup.Path),
                                    std::hash<uintptr_t>{}(lookup.Owner));
    if (lookup.Parent != nullptr) {
        hash = Math::HashCombine(hash, std::hash<std::string>{}(lookup.Parent->GetPath()));
    }
    return hash;
}
#endif

ResourceManager::ResourceManager(std::shared_ptr<ThreadPool> threadPool, std::shared_ptr<Keystore> keystore)
    : Component("ResourceManager"), mThreadPool(std::move(threadPool)), mKeystore(std::move(keystore)) {
}

void ResourceManager::OnInit(const nlohmann::json& initArgs) {
    auto archivePaths = initArgs.value("archivePaths", std::vector<std::string>{});
    auto hashesVec = initArgs.value("validHashes", std::vector<uint32_t>{});
    std::unordered_set<uint32_t> validHashes(hashesVec.begin(), hashesVec.end());

    mResourceLoader =
        std::make_shared<ResourceLoader>(std::dynamic_pointer_cast<ResourceManager>(GetSharedComponent()));
    mArchiveManager =
        std::make_shared<ArchiveManager>(std::dynamic_pointer_cast<ResourceManager>(GetSharedComponent()), mKeystore);
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    PublishResourceCacheGeneration();
#endif
    GetArchiveManager()->Init(archivePaths, validHashes);

    if (!mArchiveManager->IsInitialized()) {
        // Nothing ever unpauses the thread pool since nothing will ever try to load the archive again.
        auto tpc = GetThreadPool();
        if (tpc) {
            tpc->Pause();
        }
        throw std::runtime_error("Failed to initialize ArchiveManager");
    }
}

ResourceManager::~ResourceManager() {
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
    StopCcmTexturePrefetch();
#endif
    SPDLOG_INFO("destruct ResourceManager");
}

#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
bool ResourceManager::CcmPrefetchMappingIsCurrent() const {
    return mAltAssetsEnabled.load(std::memory_order_acquire) &&
           mRawPrefetchArchiveManager == mArchiveManager.get() &&
           mRawPrefetchRevision == mArchiveManager->GetMappingRevision() && !mRawPrefetchArchive.expired();
}

void ResourceManager::PrepareCcmTexturePrefetch(std::span<const RawPrefetchEntry> entries, bool retainDoors,
                                                bool prepareBobombs) {
    mCcmDoorRetentionEnabled = retainDoors;
    std::vector<RawPrefetchEntry> admitted;
    std::shared_ptr<Archive> selected;
    size_t bytes = 0;
    // Both pools require the exact same live Render96 archive owner.
    const auto admit = [&](std::span<const RawPrefetchEntry> candidates, std::vector<RawPrefetchEntry>& output) {
        output.reserve(candidates.size());
        for (const auto& entry : candidates) {
            const std::string path(entry.path);
            const auto isMapped = [&](const std::string& candidate) {
                return mArchiveManager->HashToString(CRC64(candidate.c_str())) != nullptr;
            };
            const auto* mapped = mArchiveManager->HashToString(CRC64(path.c_str()));
            const std::string alternate = IResource::gAltAssetPrefix + path;
            if (!mapped || *mapped != path || isMapped(alternate) ||
                isMapped(path + ".meta") || isMapped(alternate + ".meta")) {
                continue;
            }
            auto archive = mArchiveManager->GetArchiveFromFile(path);
            if (!archive || (selected && archive != selected) ||
                std::filesystem::path(archive->GetPath()).lexically_normal() != "mods/Render96-Models.o2r") {
                continue;
            }
            selected = std::move(archive);
            output.push_back(entry);
        }
    };
    try {
        if (IsAltAssetsEnabled() && entries.size() <= CcmRawTexturePrefetch::Capacity) {
            admit(entries, admitted);
            for (const auto& entry : admitted) {
                bytes += entry.size;
            }
        }
        if (!admitted.empty()) {
            mRawPrefetchArchivePath = selected->GetPath();
            mRawPrefetch = std::make_unique<CcmRawTexturePrefetch>(admitted, retainDoors);
            mRawPrefetchArchiveManager = mArchiveManager.get();
            mRawPrefetchArchive = selected;
            mRawPrefetchRevision = mArchiveManager->GetMappingRevision();
        }
    } catch (const std::exception&) {
        // Stock loading remains available if preparation fails.
    }
    SPDLOG_INFO("CCM raw texture prefetch admission: selected={} eligible={} bytes={}",
                entries.size(), mRawPrefetch ? admitted.size() : 0, mRawPrefetch ? bytes : 0);
    if (retainDoors) {
        for (size_t i = 0; i < CcmRawTexturePrefetch::DoorPaths.size(); ++i) {
            const bool eligible = mRawPrefetch &&
                mRawPrefetch->DoorStatus(i).cut != CcmRawTexturePrefetch::DoorCut::Ineligible;
            SPDLOG_INFO("CCM door ready v1 admission path={} eligible={}", CcmRawTexturePrefetch::DoorPaths[i], eligible ? 1 : 0);
        }
    }
    if (prepareBobombs) {
        try {
            if (mRawPrefetch && CcmPrefetchMappingIsCurrent()) {
                std::vector<RawPrefetchEntry> bobombs;
                admit(CcmBobombReadiness::Entries, bobombs);
                if (!bobombs.empty()) {
                    mCcmBobombReadiness = std::make_unique<CcmBobombReadiness>(bobombs, mRawPrefetchArchivePath);
                }
            }
        } catch (const std::exception&) {
            // This treatment is independent of the original batch and door tail.
        }
        for (size_t i = 0; i < CcmBobombReadiness::Entries.size(); ++i) {
            const bool eligible = mCcmBobombReadiness && mCcmBobombReadiness->Admitted(i);
            SPDLOG_INFO("CCM Bob-omb ready v1 admission path={} eligible={}",
                        CcmBobombReadiness::Entries[i].path, eligible ? 1 : 0);
        }
    }
}

void ResourceManager::StartCcmTexturePrefetch(const char* route) {
    if (!mRawPrefetch || mRawPrefetchTriggered) {
        return;
    }
    mRawPrefetchTriggered = true;
    bool dispatched = false;
    if (CcmPrefetchMappingIsCurrent()) {
        try {
            mRawPrefetch->Start(mRawPrefetchArchivePath, [](const auto& result) {
                SPDLOG_INFO("CCM raw texture prefetch worker: ready={} failed={} skipped={} bytes={} elapsed_ms={:.3f}",
                            result.ready, result.failed, result.skipped, result.bytes, result.elapsedMs);
            });
            dispatched = true;
        } catch (const std::exception&) {
            // A failed dispatch leaves these bytes to stock loading.
        }
    }
    mRawPrefetchFinished = !dispatched;
    SPDLOG_INFO("CCM raw texture prefetch trigger: route={} dispatched={}", route, dispatched ? 1 : 0);
}

bool ResourceManager::BeginCcmTexturePrefetchDraw(bool doorVisit, uint32_t push) {
    const bool bobombActive = mCcmBobombReadiness && mCcmBobombReadiness->Active();
    if (!mRawPrefetchTriggered || (mRawPrefetchFinished && !mCcmDoorTailActive && !bobombActive)) {
        return false;
    }
    mCcmDoorPush = push;
    if (!CcmPrefetchMappingIsCurrent()) {
        ExpireCcmTexturePrefetch("assets_changed");
        return false;
    }
    mCcmDoorVisit = doorVisit;
    if (bobombActive) {
        if (doorVisit) {
            mCcmBobombReadiness->BeginDraw();
        } else {
            mCcmBobombReadiness->Close("area_exit", push);
        }
    }
    if (mCcmDoorTailActive) {
        if (!doorVisit) {
            CloseCcmDoorReadiness("area_exit");
            return false;
        }
        mCcmDoorTailDraw = true;
    } else if (!mRawPrefetchFinished) {
        mActiveRawPrefetch.store(mRawPrefetch.get(), std::memory_order_release);
    }
    return !mRawPrefetchFinished || mCcmDoorTailDraw || (bobombActive && doorVisit);
}

void ResourceManager::SetCcmDoorReadinessSlot(uint16_t slot) {
    mCcmDoorSlot = slot;
}

void ResourceManager::EndCcmTexturePrefetchDraw(bool complete) {
    mActiveRawPrefetch.store(nullptr, std::memory_order_release);
    if (mCcmDoorTailDraw) {
        mCcmDoorTailDraw = false;
        if (complete) {
            ++mCcmDoorPairs;
        }
        ReportCcmDoorHits();
        if (!mRawPrefetch->HasReadyDoors()) {
            CloseCcmDoorReadiness("demand");
        } else if (!complete) {
            CloseCcmDoorReadiness("draw_unavailable");
        } else if (mCcmDoorPairs == CcmRawTexturePrefetch::DoorPairLimit) {
            CloseCcmDoorReadiness("timeout");
        }
    } else if (complete && !mRawPrefetchFinished) {
        RetireCcmTexturePrefetch("draw", mCcmDoorRetentionEnabled && mCcmDoorVisit);
        if (mCcmBobombReadiness && mCcmDoorVisit) {
            mCcmBobombReadiness->Arm();
        }
        return;
    }
    if (mCcmBobombReadiness && mCcmBobombReadiness->Active()) {
        mCcmBobombReadiness->EndDraw(complete, mCcmDoorPush);
    }
}

void ResourceManager::CloseCcmTextureReadiness(const char* reason) {
    CloseCcmDoorReadiness(reason);
    if (mCcmBobombReadiness) {
        mCcmBobombReadiness->Close(reason, mCcmDoorPush);
    }
}

void ResourceManager::ExpireCcmTexturePrefetch(const char* reason) {
    CloseCcmTextureReadiness(reason);
    RetireCcmTexturePrefetch(reason, false);
}

void ResourceManager::RetireCcmTexturePrefetch(const char* reason, bool keepReadyDoors) {
    if (!mRawPrefetchTriggered || mRawPrefetchFinished) {
        return;
    }
    mRawPrefetchFinished = true;
    mActiveRawPrefetch.store(nullptr, std::memory_order_release);
    const auto closed = mRawPrefetch->Cancel(keepReadyDoors);
    const auto demand = mRawPrefetch->Demand();
    SPDLOG_INFO("CCM raw texture prefetch finish: reason={} hits={} demand_misses={} unused_ready={} unused_pending={}",
                reason, demand.hits, demand.fallbacks, closed.unusedReady, closed.unusedPending);
    if (!keepReadyDoors) {
        return;
    }

    using Cut = CcmRawTexturePrefetch::DoorCut;
    for (size_t i = 0; i < CcmRawTexturePrefetch::DoorPaths.size(); ++i) {
        const auto& receipt = mRawPrefetch->DoorStatus(i);
        const bool retained = receipt.cut == Cut::Retained;
        const char* state = "ineligible";
        if (receipt.cut == Cut::NotReady) {
            state = "not_ready";
        } else if (receipt.cut == Cut::AlreadyDemanded) {
            state = "already_demanded";
        } else if (retained) {
            state = "retained";
        }
        mCcmDoorRetained += retained;
        SPDLOG_INFO("CCM door ready v1 cut path={} push={} state={} bytes={} publish_n={} publish_ns={}",
                    CcmRawTexturePrefetch::DoorPaths[i], mCcmDoorPush, state, receipt.bytes,
                    retained ? 1 : 0, receipt.publishNs);
    }
    mCcmDoorTailActive = true;
    if (!mRawPrefetch->HasReadyDoors()) {
        CloseCcmDoorReadiness("nothing_ready");
    }
}

void ResourceManager::ReportCcmDoorHits() {
    for (size_t i = 0; i < CcmRawTexturePrefetch::DoorPaths.size(); ++i) {
        const auto& receipt = mRawPrefetch->DoorStatus(i);
        if (receipt.pair == 0 || (mCcmDoorReported & (1u << i))) {
            continue;
        }
        mCcmDoorReported |= 1u << i;
        ++mCcmDoorHits;
        SPDLOG_INFO("CCM door ready v1 hit path={} push={} slot={} pair={} bytes={} take_ns={} age_ns={}",
                    CcmRawTexturePrefetch::DoorPaths[i], receipt.push, receipt.slot, receipt.pair,
                    receipt.bytes, receipt.takeNs, receipt.ageNs);
    }
}

void ResourceManager::CloseCcmDoorReadiness(const char* reason) {
    if (!mCcmDoorTailActive) {
        return;
    }
    mCcmDoorTailActive = false;
    mCcmDoorTailDraw = false;
    ReportCcmDoorHits();
    unsigned unused = 0;
    for (size_t i = 0; i < CcmRawTexturePrefetch::DoorPaths.size(); ++i) {
        const auto& receipt = mRawPrefetch->DoorStatus(i);
        if (receipt.cut != CcmRawTexturePrefetch::DoorCut::Retained || receipt.pair != 0) {
            continue;
        }
        ++unused;
        const auto age = mRawPrefetch->CloseReadyDoor(i);
        SPDLOG_INFO("CCM door ready v1 unused path={} push={} pairs={} reason={} bytes={} age_ns={}",
                    CcmRawTexturePrefetch::DoorPaths[i], mCcmDoorPush, mCcmDoorPairs, reason, receipt.bytes, age);
    }
    SPDLOG_INFO("CCM door ready v1 end push={} pairs={} reason={} retained={} hits={} unused={}",
                mCcmDoorPush, mCcmDoorPairs, reason, mCcmDoorRetained, mCcmDoorHits, unused);
}

void ResourceManager::StopCcmTexturePrefetch() {
    ExpireCcmTexturePrefetch("shutdown");
    if (mRawPrefetch) {
        mRawPrefetch->Stop();
    }
    if (mCcmBobombReadiness) {
        mCcmBobombReadiness->Stop();
    }
}
#endif

std::shared_ptr<File> ResourceManager::LoadFileProcess(const std::string& filePath) {
    auto file = mArchiveManager->LoadFile(filePath);
    if (file != nullptr) {
        SPDLOG_TRACE("Loaded File {} on ResourceManager", filePath);
    } else {
        SPDLOG_TRACE("Could not load File {} in ResourceManager", filePath);
    }
    return file;
}

std::shared_ptr<File> ResourceManager::LoadFileProcess(const ResourceIdentifier& identifier) {
    if (identifier.Parent == nullptr) {
        return LoadFileProcess(identifier.Path);
    }
    auto archive = identifier.Parent;
    auto file = archive->LoadFile(identifier.Path);
    if (file != nullptr) {
        SPDLOG_TRACE("Loaded File {} on ResourceManager", identifier.Path);
    } else {
        SPDLOG_TRACE("Could not load File {} in ResourceManager", identifier.Path);
    }
    return file;
}

std::shared_ptr<IResource> ResourceManager::LoadResourceProcess(const ResourceIdentifier& identifier, bool loadExact,
                                                                std::shared_ptr<ResourceInitData> initData,
                                                                Fast::TextureSplitLeg* leg,
                                                                [[maybe_unused]] const CcmReadyTextureDraw* readyDraw) {
    // Check for and remove the OTR signature
    if (OtrSignatureCheck(identifier.Path.c_str())) {
        const auto newFilePath = identifier.Path.substr(7);
        return LoadResourceProcess({ newFilePath, identifier.Owner, identifier.Parent }, false, initData);
    }

    // Cache the starts_with check to avoid repeated string comparisons
    const bool isAltPath = identifier.Path.starts_with(IResource::gAltAssetPrefix);
    const bool shouldCheckAlt = !loadExact && mAltAssetsEnabled && !isAltPath;

    // Attempt to load the alternate version of the asset, if we fail then we continue trying to load the standard
    // asset.
    if (shouldCheckAlt) {
        std::string altPath = IResource::gAltAssetPrefix;
        altPath += identifier.Path;
        auto altResource =
            LoadResourceProcess({ std::move(altPath), identifier.Owner, identifier.Parent }, loadExact, initData);

        if (altResource != nullptr) {
            return altResource;
        }
    }

    // While waiting in the queue, another thread could have loaded the resource.
    // In a last attempt to avoid doing work that will be discarded, let's check if the cached version exists.
    auto cacheLine = CheckCache(identifier, loadExact);
    auto cachedResource = GetCachedResource(cacheLine);
    if (cachedResource != nullptr) {
        return cachedResource;
    }

    // Check for resource load errors which can indicate an alternate asset.
    // If we are attempting to load an alternate asset, we can return null
    if (!loadExact && mAltAssetsEnabled && isAltPath) {
        if (std::holds_alternative<ResourceLoadError>(cacheLine)) {
            try {
                // If we have attempted to cache an alternate asset, but failed, we return nullptr and rely on the
                // calling function to return a regular asset. If we have NOT attempted load already, attempt the load.
                auto loadError = std::get<ResourceLoadError>(cacheLine);
                if (loadError != ResourceLoadError::NotCached) {
                    return nullptr;
                }
            } catch (std::bad_variant_access const& e) {
                // This should never happen. The holds_alternative check above should prevent it.
                SPDLOG_ERROR("Unexpected bad_variant_access in LoadResourceProcess: {}", e.what());
            }
        }
    }

    Fast::TextureSplitTimer fileTimer(leg ? &leg->file : nullptr);
    // Get the file from the OTR
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
    std::shared_ptr<File> file;
    auto* prefetch = mActiveRawPrefetch.load(std::memory_order_acquire);
    if (readyDraw) {
        if (readyDraw->doorPool) {
            file = readyDraw->doorPool->TakeReadyDoor(identifier.Path, readyDraw->push, readyDraw->slot, readyDraw->pair);
        } else {
            file = readyDraw->bobomb->Take(identifier.Path, readyDraw->push, readyDraw->slot, readyDraw->pair);
        }
    } else if (prefetch && loadExact && identifier.Owner == 0 && !identifier.Parent && !initData &&
               CcmPrefetchMappingIsCurrent()) {
        file = prefetch->Take(identifier.Path);
    }
    if (!file) {
        file = LoadFileProcess(identifier.Path);
    }
#else
    auto file = LoadFileProcess(identifier.Path);
#endif
    fileTimer.Stop();
    if (leg) {
        leg->fileFound = file != nullptr;
    }
    if (file == nullptr) {
        SPDLOG_TRACE("Failed to load resource file at path {}", identifier.Path);
        // Release any displaced resource after unlocking: its destructor can load resources.
        decltype(mResourceCache)::mapped_type replaced = ResourceLoadError::NotFound;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            std::swap(mResourceCache[identifier], replaced);
#ifdef GHOSTSHIP_SWITCH_DEKO3D
            PublishResourceCacheGeneration();
#endif
        }
        return nullptr;
    }

    // Transform the raw data into a resource
    Fast::TextureSplitTimer decodeTimer(leg ? &leg->decode : nullptr);
    auto resource = GetResourceLoader()->LoadResource(identifier.Path, file, initData);
    decodeTimer.Stop();

    // Another thread could have loaded the resource while we were processing, so we want to check before setting to
    // the cache.
    cachedResource = GetCachedResource(identifier, true);

    std::shared_ptr<IResource> discarded;
    CacheEntry replaced = ResourceLoadError::NotFound;
    {
        const std::lock_guard<std::mutex> lock(mMutex);

        if (cachedResource != nullptr) {
            // Keep any displaced owner alive until after releasing the cache lock.
            discarded = std::move(resource);
            resource = cachedResource;
        }

        if (resource != nullptr) {
            replaced = resource;
        }
        std::swap(mResourceCache[identifier], replaced);
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        PublishResourceCacheGeneration();
#endif
    }

    if (resource != nullptr) {
        SPDLOG_TRACE("Loaded Resource {} on ResourceManager", identifier.Path);
    } else {
        SPDLOG_TRACE("Resource load FAILED {} on ResourceManager", identifier.Path);
    }

    return resource;
}

std::shared_ptr<IResource> ResourceManager::LoadResourceProcess(const std::string& filePath, bool loadExact,
                                                                std::shared_ptr<ResourceInitData> initData) {
    return LoadResourceProcess({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact, initData);
}

std::shared_future<std::shared_ptr<IResource>>
ResourceManager::LoadResourceAsync(const ResourceIdentifier& identifier, bool loadExact, BS::priority_t priority,
                                   std::shared_ptr<ResourceInitData> initData) {
    // Check for and remove the OTR signature
    if (OtrSignatureCheck(identifier.Path.c_str())) {
        auto newFilePath = identifier.Path.substr(7);
        return LoadResourceAsync({ newFilePath, identifier.Owner, identifier.Parent }, loadExact, priority);
    }

    // Check the cache before queueing the job.
    auto cacheCheck = GetCachedResource(identifier, loadExact);
    if (cacheCheck) {
        auto promise = std::make_shared<std::promise<std::shared_ptr<IResource>>>();
        promise->set_value(cacheCheck);
        return promise->get_future().share();
    }

    return QueueResourceLoad(identifier, loadExact, priority, initData);
}

std::shared_future<std::shared_ptr<IResource>>
ResourceManager::QueueResourceLoad(const ResourceIdentifier& identifier, bool loadExact, BS::priority_t priority,
                                   std::shared_ptr<ResourceInitData> initData, Fast::TextureSplitLeg* leg,
                                   [[maybe_unused]] bool joinedDraw) {
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
    // The three scoped call sites join this job before the owner can end
    // the draw. A previously submitted job never sees the retained files.
    const auto& doorPaths = CcmRawTexturePrefetch::DoorPaths;
    const bool eligible = joinedDraw && mCcmDoorTailDraw && loadExact && identifier.Owner == 0 &&
        !identifier.Parent && !initData &&
        std::find(doorPaths.begin(), doorPaths.end(), identifier.Path) != doorPaths.end() &&
        CcmPrefetchMappingIsCurrent();
    CcmReadyTextureDraw readyDraw;
    if (eligible) {
        readyDraw = { mRawPrefetch.get(), nullptr, mCcmDoorPush, mCcmDoorSlot, mCcmDoorPairs + 1 };
    } else if (joinedDraw && mCcmBobombReadiness && loadExact && identifier.Owner == 0 &&
               !identifier.Parent && !initData && mCcmBobombReadiness->CanSupply(identifier.Path) &&
               CcmPrefetchMappingIsCurrent()) {
        readyDraw = { nullptr, mCcmBobombReadiness.get(), mCcmDoorPush, mCcmDoorSlot,
                      mCcmBobombReadiness->DrawPair() };
    }
#endif
    return GetThreadPool()->Get()->submit_task(
        [this, identifier, loadExact, initData, leg
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
         , readyDraw
#endif
        ]() -> std::shared_ptr<IResource> {
            // Probe storage belongs to the synchronous caller through future.get().
            Fast::TextureSplitTimer worker(leg ? &leg->worker : nullptr);
            if (leg) {
                leg->workerStart = worker.Start();
            }
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
            return LoadResourceProcess(identifier, loadExact, initData, leg,
                                       readyDraw.doorPool || readyDraw.bobomb ? &readyDraw : nullptr);
#else
            return LoadResourceProcess(identifier, loadExact, initData, leg);
#endif
        },
        priority);
}

std::shared_future<std::shared_ptr<IResource>>
ResourceManager::LoadResourceAsync(const std::string& filePath, bool loadExact, BS::priority_t priority,
                                   std::shared_ptr<ResourceInitData> initData) {
    return LoadResourceAsync({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact, priority, initData);
}

std::shared_ptr<IResource> ResourceManager::LoadResource(const ResourceIdentifier& identifier, bool loadExact,
                                                         std::shared_ptr<ResourceInitData> initData) {
    return LoadResourceSynchronous(identifier, loadExact, initData, nullptr);
}

std::shared_ptr<IResource> ResourceManager::LoadResourceSynchronous(const ResourceIdentifier& identifier, bool loadExact,
                                                                    std::shared_ptr<ResourceInitData> initData,
                                                                    Fast::TextureSplitLeg* leg) {
    std::shared_ptr<IResource> resource;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    if (Fast3dResourceLoadScope::Active() && !OtrSignatureCheck(identifier.Path.c_str())) {
        Fast::TextureSplitTimer lookup(leg ? &leg->lookup : nullptr);
        auto cache = CheckCache(identifier, loadExact);
        if (leg) {
            leg->cache = TextureCacheState(cache);
        }
        auto cached = GetCachedResource(std::move(cache));
        lookup.Stop();
        if (cached) {
            if (leg) {
                leg->warm = leg->found = true;
            }
            return cached;
        }
        Fast::TextureSplitTimer queue(leg ? &leg->queue : nullptr);
        if (leg) {
            leg->queueStart = queue.Start();
        }
        resource = QueueResourceLoad(identifier, loadExact, BS::pr::highest, initData, leg, /*joinedDraw=*/true).get();
        queue.Stop();
    } else
#endif
    {
        Fast::TextureSplitTimer indirect(leg ? &leg->indirect : nullptr);
        resource = LoadResourceAsync(identifier, loadExact, BS::pr::highest, initData).get();
    }
    if (leg) {
        leg->found = resource != nullptr;
    }
    if (resource == nullptr) {
        SPDLOG_TRACE("Failed to load resource file at path {}", identifier.Path);
    }
    return resource;
}

std::shared_ptr<IResource> ResourceManager::LoadResource(const std::string& filePath, bool loadExact,
                                                         std::shared_ptr<ResourceInitData> initData) {
    return LoadResource({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact, initData);
}

#ifdef GHOSTSHIP_SWITCH_DEKO3D
std::shared_ptr<IResource> ResourceManager::LoadCcmTextureResource(const std::string& filePath,
                                                                   Fast::TextureSplitLeg* leg) {
    const ResourceIdentifier identifier(filePath, mDefaultCacheOwner, mDefaultCacheArchive);
    return LoadResourceSynchronous(identifier, /*loadExact=*/true, nullptr, leg);
}

std::shared_ptr<IResource> ResourceManager::LoadFast3dExactTexture(const std::string& filePath, uint64_t* unmappedCount,
                                                                  Fast::TextureSplitLeg* leg) {
    return LoadFast3dExactTexture(filePath, unmappedCount, nullptr, leg);
}

std::shared_ptr<IResource> ResourceManager::LoadFast3dExactTexture(const std::string& filePath, uint64_t* unmappedCount,
                                                                  ExactTextureOutcome* outcome, Fast::TextureSplitLeg* leg) {
    if (leg) {
        leg->exact = true;
    }
    if (outcome) {
        *outcome = ExactTextureOutcome::Other;
    }
    if (!Fast3dResourceLoadScope::Active() || OtrSignatureCheck(filePath.c_str())) {
        return leg ? LoadCcmTextureResource(filePath, leg) : LoadResource(filePath, /*loadExact=*/true);
    }

    const ResourceIdentifierLookup lookup{filePath, mDefaultCacheOwner, mDefaultCacheArchive.get()};
    Fast::TextureSplitTimer lookupTimer(leg ? &leg->lookup : nullptr);
    auto cacheLine = CheckBorrowedCache(lookup, /*loadExact=*/true);
    const auto* loadError = std::get_if<ResourceLoadError>(&cacheLine);
    if (leg) {
        leg->cache = TextureCacheState(cacheLine);
    }
    lookupTimer.Stop();
    // The first miss still goes through the worker and records NotFound. Check the live
    // index on repeat misses so a newly mapped texture takes the regular load path.
    if (unmappedCount && !lookup.Parent && loadError && *loadError == ResourceLoadError::NotFound) {
        Fast::TextureSplitTimer mapTimer(leg ? &leg->map : nullptr);
        const bool unmapped = mArchiveManager->HashToString(CRC64(filePath.c_str())) == nullptr;
        mapTimer.Stop();
        if (unmapped) {
            if (leg) {
                leg->unmapped = true;
            }
            ++*unmappedCount;
            if (outcome) {
                *outcome = ExactTextureOutcome::Unmapped;
            }
            return nullptr;
        }
    }
    Fast::TextureSplitTimer cacheTimer(leg ? &leg->lookup : nullptr);
    auto cached = GetCachedResource(std::move(cacheLine));
    cacheTimer.Stop();
    if (cached) {
        if (leg) {
            leg->warm = leg->found = true;
        }
        if (outcome) {
            *outcome = ExactTextureOutcome::Warm;
        }
        return cached;
    }

    const ResourceIdentifier identifier(filePath, mDefaultCacheOwner, mDefaultCacheArchive);
    Fast::TextureSplitTimer queue(leg ? &leg->queue : nullptr);
    if (leg) {
        leg->queueStart = queue.Start();
    }
    auto resource = QueueResourceLoad(identifier, /*loadExact=*/true, BS::pr::highest, nullptr, leg, /*joinedDraw=*/true).get();
    queue.Stop();
    if (leg) {
        leg->found = resource != nullptr;
    }
    if (resource == nullptr) {
        SPDLOG_TRACE("Failed to load resource file at path {}", identifier.Path);
    }
    return resource;
}
#endif

#ifdef GHOSTSHIP_SWITCH_DEKO3D
#include "render96-material-selection.inc"
#endif

std::shared_ptr<IResource> ResourceManager::LoadResource(uint64_t crc, bool loadExact,
                                                         std::shared_ptr<ResourceInitData> initData) {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    return LoadHashedResource(crc, loadExact, std::move(initData), nullptr);
}

std::shared_ptr<IResource> ResourceManager::LoadFast3dHashList(uint64_t crc, Fast3dHashListOwners& owners) {
    ++owners.counts.requests;
    return LoadHashedResource(crc, false, nullptr, &owners);
}

std::shared_ptr<IResource> ResourceManager::LoadHashedResource(uint64_t crc, bool loadExact,
                                                               std::shared_ptr<ResourceInitData> initData,
                                                               Fast3dHashListOwners* owners) {
    ResolvedHashState resolved;
    if (owners && owners->resolveRequests && Fast3dResourceLoadScope::Active() &&
        mDefaultCacheOwner == 0 && !mDefaultCacheArchive) {
        // A publication is valid only for the mapping observed before the name lookup.
        resolved = {mArchiveManager.get(), mArchiveManager->GetMappingRevision(),
                    mResourceCacheGeneration.load(std::memory_order_acquire),
                    mAltAssetsEnabled.load(std::memory_order_acquire)};
        if (auto cached = FindResolvedFast3dHashListOwner(crc, resolved, *owners)) {
            return cached;
        }
    }
#endif
    const std::string* hashStr = GetArchiveManager()->HashToString(crc);
    if (hashStr == nullptr || hashStr->length() == 0) {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        if (owners) {
            ++owners->counts.fallbacks;
        }
#endif
        SPDLOG_TRACE("ResourceLoad: Unknown crc {}\n", crc);
        return nullptr;
    }

#ifdef GHOSTSHIP_SWITCH_DEKO3D
    if (Fast3dResourceLoadScope::Active() && !OtrSignatureCheck(hashStr->c_str())) {
        const ResourceIdentifierLookup lookup{ *hashStr, mDefaultCacheOwner, mDefaultCacheArchive.get() };
        if (owners) {
            if (auto cached = SelectFast3dHashListOwner(crc, lookup, *owners, resolved.archive ? &resolved : nullptr)) {
                return cached;
            }
            ++owners->counts.fallbacks;
        } else if (auto cached = GetCachedResource(CheckBorrowedCache(lookup, loadExact))) {
            return cached;
        }
        const ResourceIdentifier identifier(*hashStr, mDefaultCacheOwner, mDefaultCacheArchive);
        auto resource = QueueResourceLoad(identifier, loadExact, BS::pr::highest, initData, nullptr, /*joinedDraw=*/true).get();
        if (resource == nullptr) {
            SPDLOG_TRACE("Failed to load resource file at path {}", identifier.Path);
        }
        return resource;
    }
#endif
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    if (owners) {
        ++owners->counts.fallbacks;
    }
#endif
    return LoadResource(*hashStr, loadExact, initData);
}

#ifdef GHOSTSHIP_SWITCH_DEKO3D
void ResourceManager::PublishResourceCacheGeneration() {
    mResourceCacheGeneration.fetch_add(1, std::memory_order_release);
}

bool ResourceManager::ResolvedHashStateIsCurrent(const ResolvedHashState& state) const {
    return mDefaultCacheOwner == 0 && !mDefaultCacheArchive &&
           state.archive == mArchiveManager.get() && state.revision == mArchiveManager->GetMappingRevision() &&
           state.alternate == mAltAssetsEnabled.load(std::memory_order_acquire) &&
           state.epoch == mResourceCacheGeneration.load(std::memory_order_acquire);
}

std::shared_ptr<IResource> ResourceManager::FindResolvedFast3dHashListOwner(uint64_t crc,
                                                                           const ResolvedHashState& state,
                                                                           Fast3dHashListOwners& owners) {
    const auto& entry = owners.entries[(crc ^ (crc >> 32)) % owners.entries.size()];
    if (entry.hash != crc || entry.epoch != state.epoch || entry.alternate != state.alternate ||
        entry.resolvedArchive != state.archive || entry.resolvedRevision != state.revision) {
        return nullptr;
    }
    auto selected = entry.resource.lock();
    if (!selected || selected->IsDirty() || !ResolvedHashStateIsCurrent(state)) {
        return nullptr;
    }
    if (owners.auditResolvedRequests || owners.audit) {
        const auto* liveName = mArchiveManager->HashToString(crc);
        const bool sameName = liveName && *liveName == entry.request;
        const auto stock = sameName ? GetCachedResource(CheckBorrowedCache({*liveName, 0, nullptr}, false)) : nullptr;
        if (selected->IsDirty() || !ResolvedHashStateIsCurrent(state)) {
            return nullptr;
        }
        if (!sameName || selected != stock || selected.owner_before(stock) || stock.owner_before(selected)) {
            SPDLOG_ERROR("Fast3D resolved hash request disagrees with stock selection for hash {}", crc);
            std::abort();
        }
        ++owners.counts.resolvedAudited;
        if (owners.audit) {
            ++owners.counts.audited;
        }
    }
    ++owners.counts.resolved;
    ++owners.counts.reused;
    return selected;
}

std::shared_ptr<IResource> ResourceManager::SelectFast3dHashListOwner(uint64_t crc,
                                                                     const ResourceIdentifierLookup& lookup,
                                                                     Fast3dHashListOwners& owners,
                                                                     const ResolvedHashState* resolved) {
    const auto epoch = mResourceCacheGeneration.load(std::memory_order_acquire);
    const bool alternate = mAltAssetsEnabled.load(std::memory_order_acquire);
    const auto sameGeneration = [&] {
        return mAltAssetsEnabled.load(std::memory_order_acquire) == alternate &&
               mResourceCacheGeneration.load(std::memory_order_acquire) == epoch;
    };
    auto& entry = owners.entries[(crc ^ (crc >> 32)) % owners.entries.size()];
    if (!resolved && entry.epoch == epoch && entry.hash == crc && entry.alternate == alternate &&
        entry.owner == lookup.Owner && entry.parent == lookup.Parent && entry.request == lookup.Path) {
        if (auto selected = entry.resource.lock(); selected && !selected->IsDirty() && sameGeneration()) {
            if (!owners.audit) {
                ++owners.counts.reused;
                return selected;
            }
            auto stock = GetCachedResource(CheckBorrowedCache(lookup, false));
            if (!selected->IsDirty() && sameGeneration()) {
                if (selected != stock || selected.owner_before(stock) || stock.owner_before(selected)) {
                    SPDLOG_ERROR("Fast3D hashed list owner disagrees with stock selection for {}", lookup.Path);
                    std::abort();
                }
                ++owners.counts.audited;
                ++owners.counts.reused;
                return selected;
            }
            // Re-select via stock if the comparison straddled invalidation.
        }
    }

    // Warm snapshots use exactly the stock alternate precedence. In particular
    // a dirty selected alternate produces a miss and reaches the ordinary worker.
    auto stock = GetCachedResource(CheckBorrowedCache(lookup, false));
    if (stock) {
        ++owners.counts.stockWarm;
        constexpr size_t maxRequestBytes = 512;
        if (lookup.Path.size() <= maxRequestBytes && !stock->IsDirty() && sameGeneration()) {
            entry = { crc, epoch, lookup.Owner, lookup.Parent, alternate, std::string(lookup.Path), stock };
            if (resolved && ResolvedHashStateIsCurrent(*resolved)) {
                entry.resolvedArchive = resolved->archive;
                entry.resolvedRevision = resolved->revision;
            }
            ++owners.counts.publications;
        }
    }
    return stock;
}
#endif

template <typename Key>
ResourceManager::CacheEntry ResourceManager::CheckCacheEntry(const Key& key) {
    const std::lock_guard<std::mutex> lock(mMutex);
    const auto cacheFind = mResourceCache.find(key);
    if (cacheFind == mResourceCache.end()) {
        return ResourceLoadError::NotCached;
    }
    return cacheFind->second;
}

#ifdef GHOSTSHIP_SWITCH_DEKO3D
ResourceManager::CacheEntry ResourceManager::CheckBorrowedCache(const ResourceIdentifierLookup& lookup,
                                                                 bool loadExact) {
    if (!loadExact && mAltAssetsEnabled && !lookup.Path.starts_with(IResource::gAltAssetPrefix)) {
        std::string altPath = IResource::gAltAssetPrefix;
        altPath.append(lookup.Path);
        auto altCacheResult = CheckCacheEntry(ResourceIdentifierLookup{ altPath, lookup.Owner, lookup.Parent });
        // A dirty alternate also takes precedence here. The shared cache
        // validation then routes it to the ordinary resource worker.
        if (std::holds_alternative<std::shared_ptr<IResource>>(altCacheResult)) {
            return altCacheResult;
        }
    }
    return CheckCacheEntry(lookup);
}
#endif

std::variant<ResourceManager::ResourceLoadError, std::shared_ptr<IResource>>
ResourceManager::CheckCache(const ResourceIdentifier& identifier, bool loadExact) {
    if (!loadExact && mAltAssetsEnabled && !identifier.Path.starts_with(IResource::gAltAssetPrefix)) {
        const auto altPath = IResource::gAltAssetPrefix + identifier.Path;
        auto altCacheResult = CheckCache({ altPath, identifier.Owner, identifier.Parent }, loadExact);

        // If the type held at this cache index is a resource, then we return it.
        // Else we attempt to load standard definition assets.
        if (std::holds_alternative<std::shared_ptr<IResource>>(altCacheResult)) {
            return altCacheResult;
        }
    }

    return CheckCacheEntry(identifier);
}

std::variant<ResourceManager::ResourceLoadError, std::shared_ptr<IResource>>
ResourceManager::CheckCache(const std::string& filePath, bool loadExact) {
    return CheckCache({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact);
}

std::shared_ptr<IResource> ResourceManager::GetCachedResource(const ResourceIdentifier& identifier, bool loadExact) {
    // Gets the cached resource based on filePath.
    return GetCachedResource(CheckCache(identifier, loadExact));
}

std::shared_ptr<IResource> ResourceManager::GetCachedResource(const std::string& filePath, bool loadExact) {
    // Gets the cached resource based on filePath.
    return GetCachedResource({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact);
}

std::shared_ptr<IResource>
ResourceManager::GetCachedResource(std::variant<ResourceLoadError, std::shared_ptr<IResource>> cacheLine) {
    // Gets the cached resource based on a cache line std::variant from the cache map.
    if (std::holds_alternative<std::shared_ptr<IResource>>(cacheLine)) {
        try {
            auto resource = std::get<std::shared_ptr<IResource>>(cacheLine);

            if (resource.use_count() <= 0) {
                return nullptr;
            }

            if (resource->IsDirty()) {
                return nullptr;
            }

            return resource;
        } catch (std::bad_variant_access const& e) {
            // This should never happen. The holds_alternative check above should prevent it.
            SPDLOG_ERROR("Unexpected bad_variant_access in GetCachedResource: {}", e.what());
        }
    }

    return nullptr;
}

std::shared_ptr<std::vector<std::shared_ptr<IResource>>>
ResourceManager::LoadResourcesProcess(const ResourceFilter& filter) {
    auto loadedList = std::make_shared<std::vector<std::shared_ptr<IResource>>>();
    auto fileList = GetArchiveManager()->ListFiles(filter.IncludeMasks, filter.ExcludeMasks);
    loadedList->reserve(fileList->size());

    for (size_t i = 0; i < fileList->size(); i++) {
        auto fileName = std::string(fileList->operator[](i));
        auto resource = LoadResource({ fileName, filter.Owner, filter.Parent });
        loadedList->push_back(resource);
    }

    return loadedList;
}

std::shared_future<std::shared_ptr<std::vector<std::shared_ptr<IResource>>>>
ResourceManager::LoadResourcesAsync(const ResourceFilter& filter, BS::priority_t priority) {
    return GetThreadPool()->Get()->submit_task(
        [this, filter]() -> std::shared_ptr<std::vector<std::shared_ptr<IResource>>> {
            return LoadResourcesProcess(filter);
        },
        priority);
}

std::shared_future<std::shared_ptr<std::vector<std::shared_ptr<IResource>>>>
ResourceManager::LoadResourcesAsync(const std::string& searchMask, BS::priority_t priority) {
    return LoadResourcesAsync({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive }, priority);
}

std::shared_ptr<std::vector<std::shared_ptr<IResource>>> ResourceManager::LoadResources(const std::string& searchMask) {
    return LoadResources({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive });
}

std::shared_ptr<std::vector<std::shared_ptr<IResource>>> ResourceManager::LoadResources(const ResourceFilter& filter) {
    return LoadResourcesAsync(filter, BS::pr::highest).get();
}

void ResourceManager::DirtyResources(const ResourceFilter& filter) {
    GetThreadPool()->Get()->submit_task([this, filter]() -> void {
        auto list = GetArchiveManager()->ListFiles(filter.IncludeMasks, filter.ExcludeMasks);

        for (const auto& key : *list.get()) {
            auto resource = GetCachedResource({ key, filter.Owner, filter.Parent });
            // If it's a resource, we will set the dirty flag, else we will just unload it.
            if (resource != nullptr) {
                resource->Dirty();
            } else {
                UnloadResource({ key, filter.Owner, filter.Parent });
            }
        }
    });
}

void ResourceManager::DirtyResources(const std::string& searchMask) {
    DirtyResources({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive });
}

void ResourceManager::UnloadResourcesAsync(const std::string& searchMask, BS::priority_t priority) {
    UnloadResourcesAsync({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive }, priority);
}

void ResourceManager::UnloadResourcesAsync(const ResourceFilter& filter, BS::priority_t priority) {
    GetThreadPool()->Get()->submit_task([this, filter]() -> void { UnloadResourcesProcess(filter); }, priority);
}

void ResourceManager::UnloadResources(const std::string& searchMask) {
    UnloadResources({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive });
}

void ResourceManager::UnloadResources(const ResourceFilter& filter) {
    UnloadResourcesProcess(filter);
}

void ResourceManager::UnloadResourcesProcess(const ResourceFilter& filter) {
    auto list = GetArchiveManager()->ListFiles(filter.IncludeMasks, filter.ExcludeMasks);

    for (const auto& key : *list.get()) {
        UnloadResource({ key, mDefaultCacheOwner, mDefaultCacheArchive });
    }
}

std::shared_ptr<ArchiveManager> ResourceManager::GetArchiveManager() {
    return mArchiveManager;
}

std::shared_ptr<ResourceLoader> ResourceManager::GetResourceLoader() {
    return mResourceLoader;
}

size_t ResourceManager::UnloadResource(const ResourceIdentifier& identifier) {
    decltype(mResourceCache)::node_type removed;
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        // Destroy the extracted resource outside the mutex. Its destructor
        // may load other resources through this manager.
        removed = mResourceCache.extract(identifier);
#ifdef GHOSTSHIP_SWITCH_DEKO3D
        if (removed) {
            PublishResourceCacheGeneration();
        }
#endif
    }
    return 0;
}

size_t ResourceManager::UnloadResource(const std::string& filePath) {
    return UnloadResource({ filePath, mDefaultCacheOwner, mDefaultCacheArchive });
}

bool ResourceManager::WriteResource(const ResourceIdentifier& identifier, const std::vector<uint8_t>& data,
                                    bool unloadFile) {
    std::shared_ptr<Archive> archive = identifier.Parent;

    if (!archive) {
        archive = mArchiveManager->GetArchiveFromFile(identifier.Path);
    }

    if (!archive) {
        return false;
    }

    if (!mArchiveManager->WriteFile(archive, identifier.Path, data)) {
        return false;
    }

    if (unloadFile) {
        UnloadResource(identifier);
    }

    return true;
}

bool ResourceManager::OtrSignatureCheck(const char* fileName) {
    static const char* sOtrSignature = "__OTR__";
    return strncmp(fileName, sOtrSignature, strlen(sOtrSignature)) == 0;
}

bool ResourceManager::IsAltAssetsEnabled() {
    return mAltAssetsEnabled;
}

void ResourceManager::SetAltAssetsEnabled(bool isEnabled) {
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    const std::lock_guard<std::mutex> lock(mMutex);
    if (mAltAssetsEnabled.load(std::memory_order_relaxed) != isEnabled) {
        mAltAssetsEnabled.store(isEnabled, std::memory_order_release);
        PublishResourceCacheGeneration();
    }
#else
    mAltAssetsEnabled.store(isEnabled, std::memory_order_release);
#endif
}

size_t ResourceManager::GetResourceSize(std::shared_ptr<IResource> resource) {
    if (resource == nullptr) {
        return 0;
    }

    return resource->GetPointerSize();
}

size_t ResourceManager::GetResourceSize(const char* name) {
    auto resource = LoadResource(name);

    return GetResourceSize(resource);
}

size_t ResourceManager::GetResourceSize(uint64_t crc) {
    auto resource = LoadResource(crc);

    return GetResourceSize(resource);
}

bool ResourceManager::GetResourceIsCustom(std::shared_ptr<IResource> resource) {
    if (resource == nullptr) {
        return false;
    }

    return resource->GetInitData()->IsCustom;
}

bool ResourceManager::GetResourceIsCustom(const char* name) {
    auto resource = LoadResource(name);

    return GetResourceIsCustom(resource);
}

bool ResourceManager::GetResourceIsCustom(uint64_t crc) {
    auto resource = LoadResource(crc);

    return GetResourceIsCustom(resource);
}

void* ResourceManager::GetResourceRawPointer(std::shared_ptr<IResource> resource) {
    if (resource == nullptr) {
        return nullptr;
    }

    return resource->GetRawPointer();
}

void* ResourceManager::GetResourceRawPointer(const char* name) {
    auto resource = LoadResource(name);

    return GetResourceRawPointer(resource);
}

void* ResourceManager::GetResourceRawPointer(uint64_t crc) {
    auto resource = LoadResource(crc);

    return GetResourceRawPointer(resource);
}

std::shared_ptr<ThreadPool> ResourceManager::GetThreadPool() {
    return mThreadPool;
}

} // namespace Ship
