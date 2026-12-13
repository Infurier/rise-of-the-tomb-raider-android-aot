#include "dispatch.h"

#include <algorithm>

namespace rottr::aot {

DispatchTable::DispatchTable(const Bundle& bundle, uint64_t code_base)
    : bundle_(bundle), code_base_(code_base) {}

DispatchResult DispatchTable::resolve(uint64_t guest_va) const {
    DispatchResult out;
    if ((guest_va & ~kThunkIndexMask) == kHleThunkBase) {
        out.kind = DispatchKind::kImport;
        out.binding_index = uint32_t(guest_va & kThunkIndexMask);
        if (out.binding_index < bundle_.imports.size()) return out;
    } else if ((guest_va & ~kThunkIndexMask) == kProcThunkBase) {
        out.kind = DispatchKind::kProc;
        out.binding_index = uint32_t(guest_va & kThunkIndexMask);
        return out;
    } else if ((guest_va & ~kThunkIndexMask) == kDxvkThunkBase) {
        out.kind = DispatchKind::kDxvk;
        out.binding_index = uint32_t(guest_va & kThunkIndexMask);
        return out;
    } else if (guest_va >= bundle_.image_base &&
               guest_va < bundle_.image_base + bundle_.size_of_image) {
        uint32_t rva = uint32_t(guest_va - bundle_.image_base);
        out.guest_rva = rva;
        const auto& entries = bundle_.entries;
        auto it = std::lower_bound(
            entries.begin(), entries.end(), rva,
            [](const BundleEntry& e, uint32_t v) {
                return e.guest_rva < v;
            });
        if (it != entries.end() && it->guest_rva == rva) {
            out.kind = DispatchKind::kCode;
            out.word_offset = it->word_offset;
            return out;
        }
    }
    out.kind = DispatchKind::kUnresolved;
    out.word_offset = bundle_.brk_stub_word;
    ++unresolved_;
    last_unresolved_ = guest_va;
    return out;
}

uint64_t DispatchTable::host_address(const DispatchResult& result) const {
    if (result.kind != DispatchKind::kCode &&
        result.kind != DispatchKind::kUnresolved)
        return 0;
    return code_base_ + uint64_t(result.word_offset) * 4;
}

bool udiv128(uint64_t hi, uint64_t lo, uint64_t divisor, uint64_t& quot,
             uint64_t& rem) {
    if (divisor == 0 || hi >= divisor) return false;  // #DE / overflow
#if defined(__SIZEOF_INT128__)
    unsigned __int128 n = ((unsigned __int128)hi << 64) | lo;
    quot = uint64_t(n / divisor);
    rem = uint64_t(n % divisor);
    return true;
#else
    // Portable long division (hi < divisor guarantees quot fits).
    uint64_t q = 0, r = hi;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((lo >> i) & 1);
        if (r >= divisor) {
            r -= divisor;
            q |= uint64_t(1) << i;
        }
    }
    quot = q;
    rem = r;
    return true;
#endif
}

bool sdiv128(int64_t hi, uint64_t lo, int64_t divisor, int64_t& quot,
             int64_t& rem) {
    if (divisor == 0) return false;
    bool neg_q = (hi < 0) != (divisor < 0);
    bool neg_r = hi < 0;
    uint64_t uhi = hi < 0 ? ~uint64_t(hi) + (lo == 0 ? 1 : 0)
                          : uint64_t(hi);
    uint64_t ulo = hi < 0 ? ~lo + 1 : lo;
    if (hi < 0 && lo != 0) uhi = ~uint64_t(hi);
    uint64_t udiv = divisor < 0 ? ~uint64_t(divisor) + 1
                                : uint64_t(divisor);
    uint64_t uq = 0, ur = 0;
    if (!udiv128(uhi, ulo, udiv, uq, ur)) return false;
    if (!neg_q && uq > uint64_t(INT64_MAX)) return false;
    if (neg_q && uq > uint64_t(INT64_MAX) + 1) return false;
    quot = neg_q ? int64_t(~uq + 1) : int64_t(uq);
    rem = neg_r ? int64_t(~ur + 1) : int64_t(ur);
    return true;
}

}  // namespace rottr::aot
