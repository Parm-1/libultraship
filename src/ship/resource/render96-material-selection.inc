namespace {
#include "render96-material-hashes.inc"

bool SameMaterialResource(const std::shared_ptr<IResource>& first, const std::shared_ptr<IResource>& second) {
    return first == second && !first.owner_before(second) && !second.owner_before(first);
}
} // namespace

ResourceManager::MaterialEntry& ResourceManager::GetMaterialEntry(uint64_t hash, Fast3dMaterialOwners& owners) {
    return owners.entries[(hash ^ (hash >> 32)) % owners.entries.size()];
}

ResourceManager::MaterialEntry ResourceManager::CurrentMaterialSelection(uint64_t hash) const {
    return {hash, mResourceCacheGeneration.load(std::memory_order_acquire), mArchiveManager.get(),
            mArchiveManager->GetMappingRevision(), mAltAssetsEnabled.load(std::memory_order_acquire), {}};
}

bool ResourceManager::MaterialSelectionIsCurrent(const MaterialEntry& selection) const {
    return selection.archive == mArchiveManager.get() &&
           selection.archiveRevision == mArchiveManager->GetMappingRevision() &&
           selection.alternate == mAltAssetsEnabled.load(std::memory_order_acquire) &&
           selection.resourceEpoch == mResourceCacheGeneration.load(std::memory_order_acquire);
}

std::shared_ptr<IResource> ResourceManager::FindMaterialOwner(const MaterialEntry& entry,
                                                             const MaterialEntry& current) const {
    if (entry.hash == current.hash && entry.resourceEpoch == current.resourceEpoch &&
        entry.archive == current.archive && entry.archiveRevision == current.archiveRevision &&
        entry.alternate == current.alternate) {
        if (auto selected = entry.resource.lock(); selected && !selected->IsDirty() && MaterialSelectionIsCurrent(current)) {
            return selected;
        }
    }
    return nullptr;
}

void ResourceManager::FinishMaterialSelection(MaterialEntry& entry, MaterialEntry current,
                                              const std::shared_ptr<IResource>& resource, bool warm,
                                              Fast3dMaterialOwners& owners) {
    if (!warm) {
        ++owners.counts.fallbacks;
        return;
    }
    ++owners.counts.stock;
    if (!resource->IsDirty() && MaterialSelectionIsCurrent(current)) {
        current.resource = resource;
        entry = std::move(current);
        ++owners.counts.publications;
    }
}

std::shared_ptr<IResource> ResourceManager::LoadFast3dMaterialTexture(uint64_t hash, const char* name,
                                                                    uint64_t& unmappedCount,
                                                                    Fast3dMaterialOwners& owners,
                                                                    Fast::TextureSplitCall* split) {
    auto* alternateLeg = split ? &split->alternate : nullptr;
    auto* requestedLeg = split ? &split->requested : nullptr;
    const auto requested = [&] {
        return requestedLeg ? LoadCcmTextureResource(name, requestedLeg) : LoadResource(name, /*loadExact=*/true);
    };
    const auto stock = [&](uint64_t& skipped) {
        const std::string alternate = IResource::gAltAssetPrefix + name;
        if (auto resource = LoadFast3dExactTexture(alternate, &skipped, alternateLeg)) {
            return resource;
        }
        return requested();
    };
    if (mDefaultCacheOwner || mDefaultCacheArchive || !Fast3dResourceLoadScope::Active() || OtrSignatureCheck(name)) {
        return stock(unmappedCount);
    }
    Fast::TextureSplitTimer snapshot(split ? &split->snapshot : nullptr);
    const auto current = CurrentMaterialSelection(hash);
    // AcquireDrawTexture chose its synchronous alternate branch. If the
    // switch changed since that decision, keep the original selection path.
    if (!current.alternate) {
        snapshot.Stop();
        return stock(unmappedCount);
    }
    auto& entry = GetMaterialEntry(hash, owners);
    auto selected = FindMaterialOwner(entry, current);
    snapshot.Stop();
    if (selected) {
        ++owners.counts.requests;
        if (owners.audit) {
            const auto before = unmappedCount;
            auto reference = stock(unmappedCount);
            if (selected->IsDirty() || !MaterialSelectionIsCurrent(current)) {
                ++owners.counts.fallbacks;
                return reference;
            }
            if (unmappedCount - before != 1 || !SameMaterialResource(selected, reference)) {
                SPDLOG_ERROR("Render96 material texture owner disagrees with stock selection for {}", name);
                std::abort();
            }
            ++owners.counts.audited;
        } else {
            // The cached route represents the stock negative alternate leg, including its receipt.
            ++unmappedCount;
        }
        ++owners.counts.reused;
        if (split) {
            split->materialOwner = true;
        }
        return selected;
    }
    Fast::TextureSplitTimer test(split ? &split->materialTest : nullptr);
    const bool known = std::binary_search(std::begin(kMaterialTextureHashes), std::end(kMaterialTextureHashes), hash);
    test.Stop();
    if (!known) {
        return stock(unmappedCount);
    }
    ++owners.counts.requests;
    const std::string alternate = IResource::gAltAssetPrefix + name;
    ExactTextureOutcome alternateOutcome;
    if (auto resource = LoadFast3dExactTexture(alternate, &unmappedCount, &alternateOutcome, alternateLeg)) {
        ++owners.counts.fallbacks;
        return resource;
    }
    if (alternateOutcome != ExactTextureOutcome::Unmapped) {
        ++owners.counts.fallbacks;
        return requested();
    }
    // In the default scoped path both exact loaders use the same key, dirty
    // validation and worker fallback. The borrowed key avoids an extra string.
    ExactTextureOutcome baseOutcome;
    auto resource = LoadFast3dExactTexture(name, nullptr, &baseOutcome, requestedLeg);
    bool warmTexture = false;
    if (baseOutcome == ExactTextureOutcome::Warm) {
        Fast::TextureSplitTimer type(split ? &split->type : nullptr);
        warmTexture = dynamic_cast<Fast::Texture*>(resource.get()) != nullptr;
    }
    FinishMaterialSelection(entry, current, resource, warmTexture, owners);
    return resource;
}

std::shared_ptr<IResource> ResourceManager::LoadFast3dMaterialLight(uint64_t hash, Fast3dMaterialOwners& owners) {
    if (mDefaultCacheOwner || mDefaultCacheArchive || !Fast3dResourceLoadScope::Active()) {
        return LoadResource(hash);
    }
    auto& entry = GetMaterialEntry(hash, owners);
    const auto current = CurrentMaterialSelection(hash);
    if (auto selected = FindMaterialOwner(entry, current)) {
        ++owners.counts.requests;
        if (owners.audit) {
            auto reference = LoadResource(hash);
            if (selected->IsDirty() || !MaterialSelectionIsCurrent(current)) {
                ++owners.counts.fallbacks;
                return reference;
            }
            if (!SameMaterialResource(selected, reference)) {
                SPDLOG_ERROR("Render96 material light owner disagrees with stock selection for hash {}", hash);
                std::abort();
            }
            ++owners.counts.audited;
        }
        ++owners.counts.reused;
        return selected;
    }
    if (!std::binary_search(std::begin(kMaterialLightHashes), std::end(kMaterialLightHashes), hash)) {
        return LoadResource(hash);
    }
    ++owners.counts.requests;
    if (const auto* name = mArchiveManager->HashToString(hash);
        name && !name->empty() && !OtrSignatureCheck(name->c_str())) {
        const ResourceIdentifierLookup lookup{*name, mDefaultCacheOwner, mDefaultCacheArchive.get()};
        if (auto resource = GetCachedResource(CheckBorrowedCache(lookup, /*loadExact=*/false))) {
            FinishMaterialSelection(entry, current, resource, dynamic_cast<Fast::Light*>(resource.get()), owners);
            return resource;
        }
        // A dirty alternate is still the selected key. Keep stock's worker
        // route; generic alternate validation must not choose the clean base.
    }
    ++owners.counts.fallbacks;
    return LoadResource(hash);
}
