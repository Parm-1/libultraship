#pragma once

namespace Ship {

class Fast3dResourceLoadScope {
  public:
    Fast3dResourceLoadScope() : mPrevious(sActive) { sActive = true; }
    ~Fast3dResourceLoadScope() { sActive = mPrevious; }

    Fast3dResourceLoadScope(const Fast3dResourceLoadScope&) = delete;
    Fast3dResourceLoadScope& operator=(const Fast3dResourceLoadScope&) = delete;

    static bool Active() { return sActive; }
    static const void* ThreadIdentity() { return &sActive; }

  private:
    inline static thread_local bool sActive = false;
    const bool mPrevious;
};

} // namespace Ship
