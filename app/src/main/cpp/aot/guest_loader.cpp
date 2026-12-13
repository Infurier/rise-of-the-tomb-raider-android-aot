#include "guest_loader.h"

#include <algorithm>
#include <cstring>

#include "hle_extra.h"
#include "translator.h"

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace rottr::aot {
namespace {

bool write_at(std::vector<uint8_t>& buf, uint32_t rva, uint64_t value,
              size_t size) {
    if (uint64_t(rva) + size > buf.size()) return false;
    std::memcpy(buf.data() + rva, &value, size);
    return true;
}

uint64_t stub_for(const HostStubs& stubs, BundleRelocKind kind) {
    switch (kind) {
        case BundleRelocKind::kDispatchCall: return stubs.dispatch_call;
        case BundleRelocKind::kDispatchJmp: return stubs.dispatch_jmp;
        case BundleRelocKind::kDiv128Unsigned:
            return stubs.div128_unsigned;
        case BundleRelocKind::kDiv128Signed: return stubs.div128_signed;
    }
    return 0;
}

}  // namespace

LoadedGuest::~LoadedGuest() {
#if defined(__linux__) || defined(__ANDROID__)
    if (image_mapping) munmap(image_mapping, image_mapping_size);
    if (code_mapping) munmap(code_mapping, code_bytes);
    if (code_memfd >= 0) close(code_memfd);
#endif
}

bool load_image_buffer(const std::vector<uint8_t>& exe_bytes,
                       const PeImage& image, const Bundle& bundle,
                       uint64_t load_base, LoadedGuest& out,
                       std::string& error) {
    if (bundle.image_base != image.image_base ||
        bundle.entry_rva != image.entry_rva) {
        error = "bundle does not match exe image/entry";
        return false;
    }
    if (bundle.header.exe_sha256_prefix != sha256_prefix(exe_bytes)) {
        error = "bundle exe hash mismatch (rebuild bundle from this exe)";
        return false;
    }
    out.image_base = load_base;
    out.entry_rva = image.entry_rva;
    out.image_buffer.assign(image.size_of_image, 0);
    // Headers first (guest code reads its own PE headers sometimes).
    size_t header_bytes = std::min<size_t>(exe_bytes.size(), 0x1000);
    header_bytes = std::min(header_bytes, out.image_buffer.size());
    std::memcpy(out.image_buffer.data(), exe_bytes.data(), header_bytes);
    for (const Section& s : image.sections) {
        if (!s.raw_size) continue;
        uint64_t dst = s.virtual_address;
        uint64_t copy = std::min<uint64_t>(
            s.raw_size, out.image_buffer.size() > dst
                            ? out.image_buffer.size() - dst
                            : 0);
        if (uint64_t(s.raw_offset) + copy > exe_bytes.size())
            copy = exe_bytes.size() > s.raw_offset
                       ? exe_bytes.size() - s.raw_offset
                       : 0;
        if (copy)
            std::memcpy(out.image_buffer.data() + dst,
                        exe_bytes.data() + s.raw_offset, size_t(copy));
    }
    // Base relocations for a non-preferred load base.
    int64_t delta = int64_t(load_base) - int64_t(image.image_base);
    out.relocations_applied = 0;
    if (delta != 0) {
        for (const BaseRelocation& r : image.relocations) {
            if (r.type == 10) {  // DIR64
                uint64_t v = 0;
                if (uint64_t(r.rva) + 8 > out.image_buffer.size())
                    continue;
                std::memcpy(&v, out.image_buffer.data() + r.rva, 8);
                write_at(out.image_buffer, r.rva,
                         uint64_t(int64_t(v) + delta), 8);
                ++out.relocations_applied;
            } else if (r.type == 3) {  // HIGHLOW
                uint32_t v = 0;
                if (uint64_t(r.rva) + 4 > out.image_buffer.size())
                    continue;
                std::memcpy(&v, out.image_buffer.data() + r.rva, 4);
                write_at(out.image_buffer, r.rva,
                         uint32_t(int64_t(v) + delta), 4);
                ++out.relocations_applied;
            }
        }
    }
    // Bind IAT slots to thunk tokens.
    out.bindings.clear();
    uint32_t index = 0;
    for (const BundleImport& imp : bundle.imports) {
        ImportBinding binding;
        binding.dll = imp.dll;
        binding.symbol = imp.symbol;
        binding.ordinal = imp.ordinal;
        binding.iat_rva = imp.iat_rva;
        if (binding.symbol.empty()) {
            if (const char* mapped = ws2_ordinal_name(imp.ordinal))
                binding.symbol = mapped;
        }
        binding.disposition =
            binding.symbol.empty()
                ? HleDisposition::kUnimplemented
                : resolve_hle(imp.dll, binding.symbol).disposition;
        // Data imports bind to real storage, never a call token.
        uint64_t data_addr =
            hle_data_object_address(imp.dll, binding.symbol);
        binding.token = data_addr
                            ? data_addr
                            : (is_dx11_entry_point(binding.symbol)
                                   ? kDxvkThunkBase
                                   : kHleThunkBase) +
                                  index;
        ++index;
        if (imp.iat_rva)
            write_at(out.image_buffer, imp.iat_rva, binding.token, 8);
        out.bindings.push_back(std::move(binding));
    }
    return true;
}

size_t patch_stub_relocations(std::vector<uint32_t>& words,
                              const Bundle& bundle, uint64_t code_base,
                              const HostStubs& stubs,
                              size_t& unbound_out) {
    size_t bound = 0;
    unbound_out = 0;
    for (const BundleRelocation& r : bundle.relocations) {
        if (r.word_index >= words.size()) {
            ++unbound_out;
            continue;
        }
        uint64_t stub = stub_for(stubs, r.kind);
        uint64_t site = code_base + uint64_t(r.word_index) * 4;
        int64_t off = stub ? int64_t(stub) - int64_t(site) : 0;
        uint32_t w = stub ? arm64_branch(int32_t(off), true) : 0;
        if (w) {
            words[r.word_index] = w;
            ++bound;
        } else {
            int64_t brk_off =
                (int64_t(bundle.brk_stub_word) - r.word_index) * 4;
            words[r.word_index] = arm64_branch(int32_t(brk_off), true);
            ++unbound_out;
        }
    }
    return bound;
}

bool load_guest(const std::vector<uint8_t>& exe_bytes,
                const PeImage& image, const Bundle& bundle,
                const HostStubs& stubs, LoadedGuest& out,
                std::string& error) {
    if (!load_image_buffer(exe_bytes, image, bundle, image.image_base,
                           out, error))
        return false;
#if defined(__linux__) || defined(__ANDROID__)
    // Map the image at its preferred base; translated absolute
    // addresses assume it. MAP_FIXED_NOREPLACE: fail, never clobber.
    size_t image_size =
        (size_t(image.size_of_image) + 4095) & ~size_t(4095);
    void* mapping = mmap(
        reinterpret_cast<void*>(uintptr_t(image.image_base)), image_size,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mapping == MAP_FAILED) {
        error = "preferred guest image base unavailable";
        return false;
    }
    std::memcpy(mapping, out.image_buffer.data(),
                out.image_buffer.size());
    out.image_buffer.clear();
    out.image_buffer.shrink_to_fit();
    out.image_mapping = mapping;
    out.image_mapping_size = image_size;

    // AOT code: patch in a copy, then memfd -> PROT_EXEC mapping.
    std::vector<uint32_t> words = bundle.words;
    out.code_bytes = words.size() * 4;
    // Code base is not known until mapped; patch against a
    // provisional base, then re-patch if the mapping differs.
    // memfd mappings honour the requested address only as a hint,
    // so patch after mapping via a second RW view is not possible
    // (W^X): instead reserve the address first with a PROT_NONE
    // mapping, patch for it, then replace it with the memfd map.
    size_t code_size = (out.code_bytes + 4095) & ~size_t(4095);
    void* reserve = mmap(nullptr, code_size, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserve == MAP_FAILED) {
        error = "cannot reserve AOT code address";
        return false;
    }
    uint64_t code_base = uint64_t(uintptr_t(reserve));
    out.stub_relocations_bound = patch_stub_relocations(
        words, bundle, code_base, stubs, out.stub_relocations_unbound);

    int fd = -1;
#if defined(SYS_memfd_create)
    fd = int(syscall(SYS_memfd_create, "rottr-aot", 0));
#endif
    if (fd < 0) {
        munmap(reserve, code_size);
        error = "memfd_create unavailable for AOT code";
        return false;
    }
    if (ftruncate(fd, off_t(code_size)) != 0 ||
        pwrite(fd, words.data(), out.code_bytes, 0) !=
            ssize_t(out.code_bytes)) {
        close(fd);
        munmap(reserve, code_size);
        error = "cannot write AOT code memfd";
        return false;
    }
    void* code = mmap(reserve, code_size, PROT_READ | PROT_EXEC,
                      MAP_PRIVATE | MAP_FIXED, fd, 0);
    if (code == MAP_FAILED) {
        close(fd);
        munmap(reserve, code_size);
        error = "cannot map AOT code executable";
        return false;
    }
    out.code_base = code_base;
    out.code_mapping = code;
    out.code_bytes = code_size;
    out.code_memfd = fd;
    return true;
#else
    (void)stubs;
    error = "guest loading requires Linux/Android";
    return false;
#endif
}

}  // namespace rottr::aot
