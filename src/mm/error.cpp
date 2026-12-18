#include "error.h"

namespace pyl::mm {

void throw_pending(ErrorState &errors) {
    // 载荷已由调用方写入 errors；PylThrown 只作为控制流载体。
    (void)errors;
    throw PylThrown{};
}

} // namespace pyl::mm
