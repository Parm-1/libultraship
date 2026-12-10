#pragma once

#include <array>
#include <atomic>

#include <unordered_map>
#include <unordered_set>
#include <string>
#ifdef GHOSTSHIP_SWITCH_DEKO3D
#include <string_view>
#if defined(__SWITCH__) && !defined(ENABLE_SCRIPTING)
#include <span>
#endif
#endif
#include <list>
#include <vector>
#include <mutex>
#include <queue>
#include <variant>
#include "ship/resource/Resource.h"
#include "ship/resource/ResourceLoader.h"
#include "ship/resource/archive/Archive.h"
#include "ship/resource/archive/ArchiveManager.h"
#include "ship/Component.h"
#include "ship/thread/ThreadPool.h"

#define BS_THREAD_POOL_ENABLE_PRIORITY
#define BS_THREAD_POOL_ENABLE_PAUSE
#include <BS_thread_pool.hpp>

namespace Fast {
struct TextureSplitCall;
struct TextureSplitLeg;
}

namespace Ship {
struct File;
class Keystore;
struct CcmReadyTextureDraw;
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
class CcmRawTexturePrefetch;
class CcmBobombReadiness;
#endif

/**
 * @brief Specifies which resources to include or exclude when performing a bulk load/unload.
 *
 * IncludeMasks and ExcludeMasks are glob-style patterns matched against resource paths.
 * Owner and Parent scope the query to resources loaded by a specific owner or from a
 * specific archive (pass 0 / nullptr to match all).
 */
struct ResourceFilter {
    ResourceFilter(const std::list<std::string>& includeMasks, const std::list<std::string>& excludeMasks,
                   const uintptr_t owner, const std::shared_ptr<Archive> parent);

    /** @brief Glob patterns that a resource path must match to be included. */
    const std::list<std::string> IncludeMasks;
    /** @brief Glob patterns that cause a matching resource to be excluded even when it matches IncludeMasks. */
    const std::list<std::string> ExcludeMasks;
    /** @brief Opaque owner handle; 0 matches resources from any owner. */
    const uintptr_t Owner = 0;
    /** @brief Archive to scope the query to; nullptr matches resources from any archive. */
    const std::shared_ptr<Archive> Parent = nullptr;
};

/**
 * @brief Uniquely identifies a cached resource by path, owner, and source archive.
 *
 * Two ResourceIdentifiers compare equal only when all three fields match, which allows
 * the same logical path to be loaded from different archives or by different owners
 * without colliding in the resource cache.
 */
struct ResourceIdentifier {
    friend struct ResourceIdentifierHash;

    ResourceIdentifier(const std::string& path, const uintptr_t owner, const std::shared_ptr<Archive> parent);
    ResourceIdentifier(std::string&& path, const uintptr_t owner, const std::shared_ptr<Archive> parent);
    bool operator==(const ResourceIdentifier& rhs) const;

    // Must be an exact path. Passing a path with a wildcard will return a fail state
    const std::string Path = "";
    /** @brief Opaque handle that identifies the owner of this cache entry. */
    const uintptr_t Owner = 0;
    /** @brief The archive from which the resource was (or should be) loaded. */
    const std::shared_ptr<Archive> Parent = nullptr;

  private:
    size_t GetHash() const;
    size_t CalculateHash();
    size_t mHash;
};

#ifdef GHOSTSHIP_SWITCH_DEKO3D
struct ResourceIdentifierLookup {
    std::string_view Path;
    uintptr_t Owner;
    Archive* Parent;
};
#endif

/**
 * @brief Hash function for ResourceIdentifier, used by unordered containers.
 */
struct ResourceIdentifierHash {
    size_t operator()(const ResourceIdentifier& rcd) const;
#ifdef GHOSTSHIP_SWITCH_DEKO3D
    using is_transparent = void;
    size_t operator()(const ResourceIdentifierLookup& lookup) const;
#endif
};

#ifdef GHOSTSHIP_SWITCH_DEKO3D
struct ResourceIdentifierEqual {
    using is_transparent = void;
    bool operator()(const ResourceIdentifier& lhs, const ResourceIdentifier& rhs) const {
        return lhs == rhs;
    }
    bool operator()(const ResourceIdentifierLookup& lhs, const ResourceIdentifier& rhs) const {
        return lhs.Owner == rhs.Owner && lhs.Parent == rhs.Parent.get() && lhs.Path == rhs.Path;
    }
    bool operator()(const ResourceIdentifier& lhs, const ResourceIdentifierLookup& rhs) const {
        return (*this)(rhs, lhs);
    }
};
#endif

/**
 * @brief Central manager for loading, caching, and unloading game resources.
 *
 * ResourceManager sits between the game code and the archive/file system. It maintains
 * an in-memory cache of loaded IResource objects, dispatches asynchronous load requests
 * to a thread pool, and delegates actual deserialization to ResourceLoader.
 *
 * **Required dependencies (constructor-injected):**
 * - **ThreadPool** — used for all asynchronous resource load/unload operations.
 * - **Keystore** — optional; passed through to ArchiveManager/Archive for signature validation.
 *
 * Obtain the instance from `Context::GetChildren().GetFirst<ResourceManager>()`.
 */
class ResourceManager : public Component {
    friend class ResourceLoader;
    typedef enum class ResourceLoadError { None, NotCached, NotFound } ResourceLoadError;

  public:
    explicit ResourceManager(std::shared_ptr<ThreadPool> threadPool = nullptr,
                             std::shared_ptr<Keystore> keystore = nullptr);
    ~ResourceManager();

#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
    struct RawPrefetchEntry {
        std::string_view path;
        size_t size;
        uint32_t crc32;
    };
    void PrepareCcmTexturePrefetch(std::span<const RawPrefetchEntry> entries, bool retainDoors, bool prepareBobombs);
    void StartCcmTexturePrefetch(const char* route);
    bool BeginCcmTexturePrefetchDraw(bool doorVisit, uint32_t push);
    void SetCcmDoorReadinessSlot(uint16_t slot);
    void CloseCcmTextureReadiness(const char* reason);
    void EndCcmTexturePrefetchDraw(bool complete);
    void ExpireCcmTexturePrefetch(const char* reason);
    void StopCcmTexturePrefetch();
#endif

    /** @brief Returns the ArchiveManager that manages the mounted archives. */
    std::shared_ptr<ArchiveManager> GetArchiveManager();
    /** @brief Returns the ResourceLoader responsible for deserializing file data. */
    std::shared_ptr<ResourceLoader> GetResourceLoader();

    /**
     * @brief Returns a resource from the cache if present, without loading from disk.
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution and uses the exact path.
     * @return Cached IResource, or nullptr if not found in the cache.
     */
    std::shared_ptr<IResource> GetCachedResource(const std::string& filePath, bool loadExact = false);

    /**
     * @brief Returns a resource from the cache using a ResourceIdentifier.
     * @param identifier Exact resource identifier including owner and parent archive.
     * @param loadExact  If true, skips alt-asset path resolution.
     * @return Cached IResource, or nullptr if not found.
     */
    std::shared_ptr<IResource> GetCachedResource(const ResourceIdentifier& identifier, bool loadExact = false);

    /**
     * @brief Loads a resource synchronously, returning it from the cache if already loaded.
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param initData  Optional metadata overrides; pass nullptr to use defaults from the file header.
     * @return Loaded (or cached) IResource, or nullptr on failure.
     */
    std::shared_ptr<IResource> LoadResource(const std::string& filePath, bool loadExact = false,
                                            std::shared_ptr<ResourceInitData> initData = nullptr);

#ifdef GHOSTSHIP_SWITCH_DEKO3D
    std::shared_ptr<IResource> LoadFast3dExactTexture(const std::string& filePath, uint64_t* unmappedCount,
                                                       Fast::TextureSplitLeg* leg = nullptr);
    std::shared_ptr<IResource> LoadCcmTextureResource(const std::string& filePath, Fast::TextureSplitLeg* leg);

    struct Fast3dMaterialOwners {
        struct Counts {
            uint64_t requests = 0;
            uint64_t reused = 0;
            uint64_t stock = 0;
            uint64_t fallbacks = 0;
            uint64_t publications = 0;
            uint64_t audited = 0;
        } counts;

        bool audit = false;

      private:
        friend class ResourceManager;
        struct Entry {
            uint64_t hash = 0;
            uint64_t resourceEpoch = 0;
            const ArchiveManager* archive = nullptr;
            uint64_t archiveRevision = 0;
            bool alternate = false;
            std::weak_ptr<IResource> resource;
        };
        std::array<Entry, 1024> entries{};
    };

    std::shared_ptr<IResource> LoadFast3dMaterialTexture(uint64_t hash, const char* name,
                                                        uint64_t& unmappedCount, Fast3dMaterialOwners& owners,
                                                        Fast::TextureSplitCall* split = nullptr);
    std::shared_ptr<IResource> LoadFast3dMaterialLight(uint64_t hash, Fast3dMaterialOwners& owners);
    struct Fast3dHashListOwners {
        struct Counts {
            uint64_t requests = 0;
            uint64_t reused = 0;
            uint64_t stockWarm = 0;
            uint64_t fallbacks = 0;
            uint64_t publications = 0;
            uint64_t audited = 0;
            uint64_t resolved = 0;
            uint64_t resolvedAudited = 0;
            uint64_t materialRequests = 0;
            uint64_t emptyMaterialSkips = 0;
        } counts;
        bool audit = false;
        bool resolveRequests = false;
        bool auditResolvedRequests = false;

      private:
        friend class ResourceManager;
        struct ResolvedState {
            const ArchiveManager* archive = nullptr;
            uint64_t revision = 0;
            uint64_t epoch = 0;
            bool alternate = false;
        };
        struct Entry {
            uint64_t hash = 0;
            uint64_t epoch = 0;
            uintptr_t owner = 0;
            Archive* parent = nullptr;
            bool alternate = false;
            std::string request;
            std::weak_ptr<IResource> resource;
            const ArchiveManager* resolvedArchive = nullptr;
            uint64_t resolvedRevision = 0;
        };
        std::array<Entry, 1024> entries{};
    };
    std::shared_ptr<IResource> LoadFast3dHashList(uint64_t hash, Fast3dHashListOwners& owners);
    // Hash owners hold generic resources. Give independent producers their own table.
    using Fast3dHashOwners = Fast3dHashListOwners;
    std::shared_ptr<IResource> LoadFast3dHash(uint64_t hash, Fast3dHashOwners& owners) {
        return LoadFast3dHashList(hash, owners);
    }
#endif

    /**
     * @brief Loads a resource synchronously, cast to the concrete type T.
     * @tparam T        Concrete resource type (must derive from IResource).
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param initData  Optional metadata overrides.
     * @return Loaded (or cached) resource cast to T, or nullptr on failure.
     */
    template <typename T>
    std::shared_ptr<T> LoadResource(const std::string& filePath, bool loadExact = false,
                                    std::shared_ptr<ResourceInitData> initData = nullptr) {
        return std::static_pointer_cast<T>(LoadResource(filePath, loadExact, std::move(initData)));
    }

    /**
     * @brief Loads a resource synchronously by ResourceIdentifier.
     * @param identifier Exact identifier (path + owner + parent archive).
     * @param loadExact  If true, skips alt-asset path resolution.
     * @param initData   Optional metadata overrides.
     * @return Loaded (or cached) IResource, or nullptr on failure.
     */
    std::shared_ptr<IResource> LoadResource(const ResourceIdentifier& identifier, bool loadExact = false,
                                            std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Loads a resource synchronously by ResourceIdentifier, cast to the concrete type T.
     * @tparam T         Concrete resource type (must derive from IResource).
     * @param identifier Exact identifier (path + owner + parent archive).
     * @param loadExact  If true, skips alt-asset path resolution.
     * @param initData   Optional metadata overrides.
     * @return Loaded (or cached) resource cast to T, or nullptr on failure.
     */
    template <typename T>
    std::shared_ptr<T> LoadResource(const ResourceIdentifier& identifier, bool loadExact = false,
                                    std::shared_ptr<ResourceInitData> initData = nullptr) {
        return std::static_pointer_cast<T>(LoadResource(identifier, loadExact, std::move(initData)));
    }

    /**
     * @brief Loads a resource synchronously by content-hash CRC.
     * @param crc       64-bit content hash identifying the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param initData  Optional metadata overrides.
     * @return Loaded IResource, or nullptr if the CRC is not found in any mounted archive.
     */
    std::shared_ptr<IResource> LoadResource(uint64_t crc, bool loadExact = false,
                                            std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Loads a resource synchronously, bypassing the cache.
     *
     * Unlike LoadResource(), this always reads from the archive even if a cached copy exists.
     *
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param initData  Optional metadata overrides.
     * @return Freshly loaded IResource, or nullptr on failure.
     */
    std::shared_ptr<IResource> LoadResourceProcess(const std::string& filePath, bool loadExact = false,
                                                   std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Loads a resource synchronously by ResourceIdentifier, bypassing the cache.
     * @param identifier Exact identifier.
     * @param loadExact  If true, skips alt-asset path resolution.
     * @param initData   Optional metadata overrides.
     * @return Freshly loaded IResource, or nullptr on failure.
     */
    std::shared_ptr<IResource> LoadResourceProcess(const ResourceIdentifier& identifier, bool loadExact = false,
                                                   std::shared_ptr<ResourceInitData> initData = nullptr,
                                                   Fast::TextureSplitLeg* leg = nullptr,
                                                   const CcmReadyTextureDraw* readyDraw = nullptr);

    /**
     * @brief Schedules an asynchronous resource load and returns a future.
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param priority  Thread-pool scheduling priority.
     * @param initData  Optional metadata overrides.
     * @return Shared future that will resolve to the loaded IResource (or nullptr on failure).
     */
    std::shared_future<std::shared_ptr<IResource>>
    LoadResourceAsync(const std::string& filePath, bool loadExact = false, BS::priority_t priority = BS::pr::normal,
                      std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Schedules an asynchronous resource load by ResourceIdentifier.
     * @param identifier Exact identifier.
     * @param loadExact  If true, skips alt-asset path resolution.
     * @param priority   Thread-pool scheduling priority.
     * @param initData   Optional metadata overrides.
     * @return Shared future that will resolve to the loaded IResource (or nullptr on failure).
     */
    std::shared_future<std::shared_ptr<IResource>>
    LoadResourceAsync(const ResourceIdentifier& identifier, bool loadExact = false,
                      BS::priority_t priority = BS::pr::normal, std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Removes a resource from the cache by ResourceIdentifier.
     * @param identifier Identifier of the resource to evict.
     * @return Number of cache entries removed (0 or 1).
     */
    size_t UnloadResource(const ResourceIdentifier& identifier);

    /**
     * @brief Removes a resource from the cache by path.
     * @param filePath Virtual path of the resource to evict.
     * @return Number of cache entries removed (0 or 1).
     */
    size_t UnloadResource(const std::string& filePath);

    /**
     * @brief Writes raw data into an archive and optionally evicts the stale cache entry.
     * @param identifier Identifier of the resource to write.
     * @param data       Raw bytes to write.
     * @param unloadFile If true, removes the old cache entry after writing.
     * @return true on success.
     */
    bool WriteResource(const ResourceIdentifier& identifier, const std::vector<uint8_t>& data, bool unloadFile);

    /**
     * @brief Loads all resources whose paths match the given glob mask.
     * @param searchMask Glob pattern (e.g. @c "textures/ui/\*" ).
     * @return Pointer to a vector of loaded IResource objects.
     */
    std::shared_ptr<std::vector<std::shared_ptr<IResource>>> LoadResources(const std::string& searchMask);

    /**
     * @brief Loads all resources matching the given filter.
     * @param filter ResourceFilter specifying include/exclude masks, owner, and parent archive.
     * @return Pointer to a vector of loaded IResource objects.
     */
    std::shared_ptr<std::vector<std::shared_ptr<IResource>>> LoadResources(const ResourceFilter& filter);

    /**
     * @brief Asynchronously loads all resources matching a glob mask.
     * @param searchMask Glob pattern.
     * @param priority   Thread-pool scheduling priority.
     * @return Shared future resolving to a vector of loaded IResource objects.
     */
    std::shared_future<std::shared_ptr<std::vector<std::shared_ptr<IResource>>>>
    LoadResourcesAsync(const std::string& searchMask, BS::priority_t priority = BS::pr::normal);

    /**
     * @brief Asynchronously loads all resources matching a filter.
     * @param filter   ResourceFilter.
     * @param priority Thread-pool scheduling priority.
     * @return Shared future resolving to a vector of loaded IResource objects.
     */
    std::shared_future<std::shared_ptr<std::vector<std::shared_ptr<IResource>>>>
    LoadResourcesAsync(const ResourceFilter& filter, BS::priority_t priority = BS::pr::normal);

    /**
     * @brief Marks as dirty all cached resources whose paths match a glob mask.
     *
     * Dirty resources remain in the cache but are flagged for reload on next access.
     *
     * @param searchMask Glob pattern.
     */
    void DirtyResources(const std::string& searchMask);

    /**
     * @brief Marks as dirty all cached resources matching a filter.
     * @param filter ResourceFilter.
     */
    void DirtyResources(const ResourceFilter& filter);

    /**
     * @brief Synchronously unloads all resources matching a glob mask.
     * @param searchMask Glob pattern.
     */
    void UnloadResources(const std::string& searchMask);

    /**
     * @brief Synchronously unloads all resources matching a filter.
     * @param filter ResourceFilter.
     */
    void UnloadResources(const ResourceFilter& filter);

    /**
     * @brief Asynchronously unloads all resources matching a glob mask.
     * @param searchMask Glob pattern.
     * @param priority   Thread-pool scheduling priority.
     */
    void UnloadResourcesAsync(const std::string& searchMask, BS::priority_t priority = BS::pr::normal);

    /**
     * @brief Asynchronously unloads all resources matching a filter.
     * @param filter   ResourceFilter.
     * @param priority Thread-pool scheduling priority.
     */
    void UnloadResourcesAsync(const ResourceFilter& filter, BS::priority_t priority = BS::pr::normal);

    /**
     * @brief Checks whether a file is a valid OTR archive by reading its header signature.
     * @param fileName Path to the file to inspect.
     * @return true if the file starts with a valid OTR signature.
     */
    bool OtrSignatureCheck(const char* fileName);

    /**
     * @brief Returns whether alt-asset (mod) loading is currently enabled.
     * @return true if alternate assets are active.
     */
    bool IsAltAssetsEnabled();

    /**
     * @brief Enables or disables alt-asset (mod) loading.
     * @param isEnabled true to enable, false to disable.
     */
    void SetAltAssetsEnabled(bool isEnabled);

    /**
     * @brief Loads raw file bytes from the archive, bypassing resource deserialization.
     * @param identifier Exact resource identifier.
     * @return Loaded File with raw buffer, or nullptr on failure.
     */
    std::shared_ptr<File> LoadFileProcess(const ResourceIdentifier& identifier);

    /**
     * @brief Loads raw file bytes from the archive by path.
     * @param filePath Virtual path of the file.
     * @return Loaded File with raw buffer, or nullptr on failure.
     */
    std::shared_ptr<File> LoadFileProcess(const std::string& filePath);

    /**
     * @brief Returns the byte size of the payload of a loaded resource.
     * @param resource Shared pointer to the resource.
     * @return Size in bytes, or 0 if the resource is null.
     */
    size_t GetResourceSize(std::shared_ptr<IResource> resource);

    /**
     * @brief Returns the byte size of the payload of a resource identified by path.
     * @param name Virtual path of the resource.
     * @return Size in bytes, or 0 if not found.
     */
    size_t GetResourceSize(const char* name);

    /**
     * @brief Returns the byte size of the payload of a resource identified by CRC.
     * @param crc 64-bit content hash.
     * @return Size in bytes, or 0 if not found.
     */
    size_t GetResourceSize(uint64_t crc);

    /**
     * @brief Returns true if the given resource originated from an alt-assets override.
     * @param resource Shared pointer to the resource.
     */
    bool GetResourceIsCustom(std::shared_ptr<IResource> resource);

    /**
     * @brief Returns true if the resource at the given path is an alt-asset override.
     * @param name Virtual path of the resource.
     */
    bool GetResourceIsCustom(const char* name);

    /**
     * @brief Returns true if the resource identified by CRC is an alt-asset override.
     * @param crc 64-bit content hash.
     */
    bool GetResourceIsCustom(uint64_t crc);

    /**
     * @brief Returns a type-erased raw pointer to the resource payload.
     * @param resource Shared pointer to the resource.
     * @return Void pointer to the payload, or nullptr if the resource is null.
     */
    void* GetResourceRawPointer(std::shared_ptr<IResource> resource);

    /**
     * @brief Returns a type-erased raw pointer to the payload of a resource by path.
     * @param name Virtual path of the resource.
     * @return Void pointer to the payload, or nullptr if not found.
     */
    void* GetResourceRawPointer(const char* name);

    /**
     * @brief Returns a type-erased raw pointer to the payload of a resource by CRC.
     * @param crc 64-bit content hash.
     * @return Void pointer to the payload, or nullptr if not found.
     */
    void* GetResourceRawPointer(uint64_t crc);

  protected:
    /**
     * @brief Component initialization hook. Mounts archives and starts the thread pool.
     *
     * Expected initArgs keys:
     * - "archivePaths" (array of strings): paths to OTR/O2R archive files or directories.
     * - "validHashes"  (array of uint32): acceptable game-version hashes; empty = all accepted.
     */
    void OnInit(const nlohmann::json& initArgs = nlohmann::json::object()) override;

    std::shared_ptr<std::vector<std::shared_ptr<IResource>>> LoadResourcesProcess(const ResourceFilter& filter);
    void UnloadResourcesProcess(const ResourceFilter& filter);
    std::variant<ResourceLoadError, std::shared_ptr<IResource>> CheckCache(const ResourceIdentifier& identifier,
                                                                           bool loadExact = false);
    std::variant<ResourceLoadError, std::shared_ptr<IResource>> CheckCache(const std::string& filePath,
                                                                           bool loadExact = false);

    std::shared_ptr<IResource> GetCachedResource(std::variant<ResourceLoadError, std::shared_ptr<IResource>> cacheLine);

  private:
    using CacheEntry = std::variant<ResourceLoadError, std::shared_ptr<IResource>>;

    template <typename Key>
    CacheEntry CheckCacheEntry(const Key& key);

#ifdef GHOSTSHIP_SWITCH_DEKO3D
    CacheEntry CheckBorrowedCache(const ResourceIdentifierLookup& lookup, bool loadExact);
    enum class ExactTextureOutcome { Other, Unmapped, Warm };
    std::shared_ptr<IResource> LoadFast3dExactTexture(const std::string& filePath, uint64_t* unmappedCount,
                                                     ExactTextureOutcome* outcome, Fast::TextureSplitLeg* leg);
    using MaterialEntry = Fast3dMaterialOwners::Entry;
    MaterialEntry& GetMaterialEntry(uint64_t hash, Fast3dMaterialOwners& owners);
    MaterialEntry CurrentMaterialSelection(uint64_t hash) const;
    bool MaterialSelectionIsCurrent(const MaterialEntry& selection) const;
    std::shared_ptr<IResource> FindMaterialOwner(const MaterialEntry& entry,
                                                 const MaterialEntry& current) const;
    void FinishMaterialSelection(MaterialEntry& entry, MaterialEntry current,
                                 const std::shared_ptr<IResource>& resource, bool warm, Fast3dMaterialOwners& owners);
    std::shared_ptr<IResource> LoadHashedResource(uint64_t crc, bool loadExact,
                                                  std::shared_ptr<ResourceInitData> initData,
                                                  Fast3dHashListOwners* owners);
    using ResolvedHashState = Fast3dHashListOwners::ResolvedState;
    bool ResolvedHashStateIsCurrent(const ResolvedHashState& state) const;
    std::shared_ptr<IResource> FindResolvedFast3dHashListOwner(uint64_t crc, const ResolvedHashState& state,
                                                             Fast3dHashListOwners& owners);
    std::shared_ptr<IResource> SelectFast3dHashListOwner(uint64_t crc, const ResourceIdentifierLookup& lookup,
                                                       Fast3dHashListOwners& owners,
                                                       const ResolvedHashState* resolved);
    // Resource publications, removals and alternate-mode changes advance this
    // generation under mMutex. Readers never access the map through the mirror.
    void PublishResourceCacheGeneration();
    std::atomic<uint64_t> mResourceCacheGeneration{1};
    std::unordered_map<ResourceIdentifier, CacheEntry, ResourceIdentifierHash, ResourceIdentifierEqual> mResourceCache;
#else
    std::unordered_map<ResourceIdentifier, CacheEntry, ResourceIdentifierHash> mResourceCache;
#endif
    std::shared_ptr<IResource> LoadResourceSynchronous(const ResourceIdentifier& identifier, bool loadExact,
                                                       std::shared_ptr<ResourceInitData> initData,
                                                       Fast::TextureSplitLeg* leg);
    std::shared_ptr<ResourceLoader> mResourceLoader;
    std::shared_ptr<ArchiveManager> mArchiveManager;
    std::mutex mMutex;
    std::atomic<bool> mAltAssetsEnabled = false;
    // Private information for which owner and archive are default.
    uintptr_t mDefaultCacheOwner = 0;
    std::shared_ptr<Archive> mDefaultCacheArchive = nullptr;
    std::shared_ptr<ThreadPool> mThreadPool;
    std::shared_ptr<Keystore> mKeystore;

    std::shared_future<std::shared_ptr<IResource>>
    QueueResourceLoad(const ResourceIdentifier& identifier, bool loadExact, BS::priority_t priority,
                      std::shared_ptr<ResourceInitData> initData, Fast::TextureSplitLeg* leg = nullptr,
                      bool joinedDraw = false);
    std::shared_ptr<ThreadPool> GetThreadPool();
#if defined(__SWITCH__) && defined(GHOSTSHIP_SWITCH_DEKO3D) && !defined(ENABLE_SCRIPTING)
    // The game thread owns setup, dispatch and retirement. Resource load
    // threads may consume during an eligible synchronous draw, and the
    // published object stays allocated through shutdown.
    std::unique_ptr<CcmRawTexturePrefetch> mRawPrefetch;
    std::unique_ptr<CcmBobombReadiness> mCcmBobombReadiness;
    std::atomic<CcmRawTexturePrefetch*> mActiveRawPrefetch{nullptr};
    const ArchiveManager* mRawPrefetchArchiveManager = nullptr;
    std::weak_ptr<Archive> mRawPrefetchArchive;
    uint64_t mRawPrefetchRevision = 0;
    std::string mRawPrefetchArchivePath;
    bool mRawPrefetchTriggered = false;
    bool mRawPrefetchFinished = false;
    bool mCcmDoorRetentionEnabled = false;
    bool mCcmDoorVisit = false;
    bool mCcmDoorTailActive = false;
    bool mCcmDoorTailDraw = false;
    uint32_t mCcmDoorPush = 0;
    uint16_t mCcmDoorSlot = 0;
    unsigned mCcmDoorPairs = 0;
    unsigned mCcmDoorRetained = 0;
    unsigned mCcmDoorHits = 0;
    unsigned mCcmDoorReported = 0;
    bool CcmPrefetchMappingIsCurrent() const;
    void RetireCcmTexturePrefetch(const char* reason, bool keepReadyDoors);
    void CloseCcmDoorReadiness(const char* reason);
    void ReportCcmDoorHits();
#endif
};
} // namespace Ship
