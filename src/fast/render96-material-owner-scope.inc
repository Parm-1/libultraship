// The active pointers follow the same serialized Interpreter::Run scope as
// the existing hashed display-list owners. Resources themselves stay weak.
using MaterialOwners = Ship::ResourceManager::Fast3dMaterialOwners;
static MaterialOwners* sMaterialTextureOwners = nullptr;
static MaterialOwners* sMaterialLightOwners = nullptr;

template <MaterialOwners*& active>
class MaterialOwnerScope {
  public:
    MaterialOwnerScope(bool enabled, bool audit) : previous(active) {
        active = nullptr;
        if (enabled && sResourceManager) {
            static std::unique_ptr<MaterialOwners> owners;
            static std::weak_ptr<Ship::ResourceManager> manager;
            if (!owners || manager.lock() != sResourceManager) {
                owners = std::make_unique<MaterialOwners>();
                manager = sResourceManager;
            }
            owners->audit = audit;
            active = owners.get();
        }
    }

    ~MaterialOwnerScope() { active = previous; }

  private:
    MaterialOwners* const previous;
};

static void ReportMaterialSelection(const char* label, MaterialOwners* owners, uint64_t frames) {
    if (owners) {
        const auto counts = owners->counts;
        SPDLOG_WARN("{}: {} requests in {} frames, {} reused, {} stock, {} fallbacks, {} publications, {} audited",
                    label, counts.requests, frames, counts.reused, counts.stock, counts.fallbacks,
                    counts.publications, counts.audited);
        owners->counts = {};
    }
}
