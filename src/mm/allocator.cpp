#include "allocator.h"

#include <cstdlib>

namespace pyl::mm {
namespace {

void *mm_default_alloc(void * /*ud*/, void *ptr, size_t /*osize*/, size_t nsize) {
    if (nsize == 0) {
        std::free(ptr);
        return nullptr;
    }
    return std::realloc(ptr, nsize);
}

} // namespace

Allocator default_allocator() noexcept {
    Allocator a;
    a.fn = &mm_default_alloc;
    a.ud = nullptr;
    return a;
}

} // namespace pyl::mm
