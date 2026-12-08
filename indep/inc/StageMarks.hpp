#pragma once
#include <atomic>

// The watchdog's and the sampler's stage detail (HP2_STAGE_DETAIL in Ecstasy.hpp, defined in
// indep/src/main.cpp), on its own for code that needs only the detail marks. Consoles only;
// nothing elsewhere.
#if defined(__PPU__) || defined(__vita__)
namespace hp2 {
extern std::atomic<int> hp2StageDetail;
// A detail mark for one block, restoring the caller's detail when the block ends.
struct Hp2StageDetailScope {
    int previous;
    explicit Hp2StageDetailScope(int detail) noexcept : previous(hp2StageDetail.load(std::memory_order_relaxed))
    { hp2StageDetail.store(detail,std::memory_order_relaxed); }
    ~Hp2StageDetailScope() { hp2StageDetail.store(previous,std::memory_order_relaxed); }
};
} // namespace hp2
#define HP2_STAGE_DETAIL(n) ::hp2::hp2StageDetail.store((n),std::memory_order_relaxed)
#define HP2_STAGE_DETAIL_SCOPE(n) const ::hp2::Hp2StageDetailScope hp2DetailScope_{(n)}
#else
#define HP2_STAGE_DETAIL(n) ((void)0)
#define HP2_STAGE_DETAIL_SCOPE(n) ((void)0)
#endif
