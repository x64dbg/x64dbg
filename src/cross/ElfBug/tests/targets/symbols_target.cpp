#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "TargetUtil.h"

namespace sym_ns
{
    struct Widget
    {
        int factor = 3;

        __attribute__((noinline)) int Compute(int x) const
        {
            return x * factor + 7;
        }
    };

    template<typename A, typename B>
    __attribute__((noinline)) B TemplateAdd(A a, B b)
    {
        return static_cast<B>(a) + b;
    }

    template<typename T>
    struct VeryLongTemplateNameWrapperForTruncationTest
    {
        T value;
    };

    using DeepLongType =
        VeryLongTemplateNameWrapperForTruncationTest<
        VeryLongTemplateNameWrapperForTruncationTest<
        VeryLongTemplateNameWrapperForTruncationTest<
        VeryLongTemplateNameWrapperForTruncationTest<
        VeryLongTemplateNameWrapperForTruncationTest<int>>>>>;

    __attribute__((noinline)) int LongTemplateSymbol(const DeepLongType & arg)
    {
        return arg.value.value.value.value.value + 1;
    }

    __attribute__((noinline, abi_tag("cxx11"))) int AbiTaggedFunc(const int x)
    {
        return x + 19;
    }
}

template<typename A, typename B>
__attribute__((noinline)) B sym_global_template(A a, B b)
{
    return static_cast<B>(a) + b + 3;
}

namespace
{
    __attribute__((noinline, used)) int sym_static_local(const int x)
    {
        return x + 11;
    }
}

extern "C"
{
    volatile int sym_ready = 0;
    volatile int sym_global_int = 12345;
    unsigned char sym_global_buf[64] = {1, 2, 3, 4};
    thread_local int sym_tls_var = 77;
    volatile uintptr_t sym_long_fn_addr = 0;
    volatile uintptr_t sym_widget_fn_addr = 0;
    volatile uintptr_t sym_abi_tagged_addr = 0;
    volatile uintptr_t sym_global_tpl_addr = 0;
    volatile uintptr_t sym_outer_inner_addr = 0;
    volatile uintptr_t sym_outer_after_inner_addr = 0;
    volatile uintptr_t sym_outer_unsized_inner_addr = 0;
    volatile uintptr_t sym_unsized_asm_addr = 0;

    __attribute__((noinline)) int sym_c_func(const int x)
    {
        return x * 2 + sym_static_local(x);
    }

    __attribute__((noinline)) int sym_alias_target(const int x)
    {
        return x + 42;
    }

    extern int sym_alias_weak(int x) __attribute__((weak, alias("sym_alias_target")));
    extern int __GI_sym_alias_target(int x) __attribute__((alias("sym_alias_target")));

    // Sized outer function containing both a sized inner label and an unsized inner label.
    __asm__(
        ".text\n"
        ".globl sym_outer_func\n"
        ".type sym_outer_func, @function\n"
        "sym_outer_func:\n"
        "  nop\n"
        "  nop\n"
        "  nop\n"
        "  nop\n"
        ".globl sym_inner_label\n"
        ".type sym_inner_label, @function\n"
        "sym_inner_label:\n"
        "  nop\n"
        "  nop\n"
        ".size sym_inner_label, . - sym_inner_label\n"
        "  nop\n"
        "  nop\n"
        ".globl sym_unsized_inner\n"
        "sym_unsized_inner:\n"
        "  nop\n"
        "  nop\n"
        "  ret\n"
        ".size sym_outer_func, . - sym_outer_func\n"
        ".globl sym_unsized_asm\n"
        "sym_unsized_asm:\n"
        "  nop\n"
        "  nop\n"
        "  nop\n"
        "  ret\n"
    );
    extern void sym_outer_func();
    extern char sym_inner_label[];
    extern char sym_unsized_inner[];
    extern void sym_unsized_asm();

    static int sym_ifunc_impl(const int x)
    {
        return x + 99;
    }

    static int (*sym_ifunc_resolver())(int)
    {
        return sym_ifunc_impl;
    }

    int sym_ifunc_call(int x) __attribute__((ifunc("sym_ifunc_resolver")));
}

int main(int argc, char** argv)
{
    volatile int acc = sym_c_func(argc);
    acc += sym_alias_target(acc);
    acc += sym_alias_weak(acc);
    acc += __GI_sym_alias_target(acc);
    acc += sym_ifunc_call(acc);
    acc += sym_tls_var;
    sym_outer_func();
    sym_unsized_asm();

    sym_ns::Widget w{5};
    acc += w.Compute(argc);
    acc += static_cast<int>(sym_ns::TemplateAdd<int, long>(argc, 10L));
    acc += sym_ns::AbiTaggedFunc(argc);
    acc += static_cast<int>(sym_global_template<int, long>(argc, 20L));

    sym_ns::DeepLongType deep{};
    deep.value.value.value.value.value = argc;
    acc += sym_ns::LongTemplateSymbol(deep);

    int* heapObj = new int(acc);
    acc += *heapObj;
    delete heapObj;

    void* mem = std::malloc(16);
    if(mem)
    {
        std::memset(mem, 0, 16);
        std::free(mem);
    }

    // Keep printf / puts / strlen imports alive without noisy stdout when argc == 1.
    if(argc > 99 && argv[0])
    {
        std::printf("%d %zu\n", static_cast<int>(acc), std::strlen(argv[0]));
        std::puts(argv[0]);
    }

    sym_long_fn_addr = reinterpret_cast<uintptr_t>(&sym_ns::LongTemplateSymbol);
    int (sym_ns::Widget::*memberPtr)(int) const = &sym_ns::Widget::Compute;
    uintptr_t widgetAddrTmp = 0;
    std::memcpy(&widgetAddrTmp, &memberPtr, sizeof(widgetAddrTmp));
    sym_widget_fn_addr = widgetAddrTmp;
    sym_abi_tagged_addr = reinterpret_cast<uintptr_t>(&sym_ns::AbiTaggedFunc);
    sym_global_tpl_addr = reinterpret_cast<uintptr_t>(&sym_global_template<int, long>);
    sym_outer_inner_addr = reinterpret_cast<uintptr_t>(sym_inner_label);
    sym_outer_after_inner_addr = reinterpret_cast<uintptr_t>(sym_inner_label) + 3;
    sym_outer_unsized_inner_addr = reinterpret_cast<uintptr_t>(sym_unsized_inner);
    sym_unsized_asm_addr = reinterpret_cast<uintptr_t>(&sym_unsized_asm);

    sym_ready = 1;
    for(;;)
        nap(1000000);
}
