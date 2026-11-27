#include <cstdio>
#include <new>
#include <string>

#include "yyshm/refcount.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

int main()
{
    constexpr std::size_t kSize = 4096;
    // C++17 对齐 new：MSVC 无 std::aligned_alloc（C11 接口不进 MSVC 的 std）
    void* mem = ::operator new(kSize, std::align_val_t{64});
    CHECK(mem != nullptr);

    auto* header = static_cast<yyshm::ShmHeader*>(mem);
    yyshm::init_header(header, yyshm::Protocol::Posix, kSize, 1, "/yymw_refcount", 1, 1);

    CHECK(header->refcount.load() == 1);
    CHECK(yyshm::retain(header) == 2);
    CHECK(yyshm::release(header) == 1);
    CHECK(yyshm::release(header) == 0);

    // 归零后不可再 retain
    CHECK(yyshm::retain(header) == 0);

    std::string err;
    CHECK(yyshm::validate_header(header, yyshm::Protocol::Posix, &err));
    yyshm::mark_dead(header);
    CHECK(!yyshm::validate_header(header, yyshm::Protocol::Posix, &err));

    ::operator delete(mem, std::align_val_t{64});
    std::printf("test_refcount: PASS\n");
    return 0;
}

#undef CHECK
