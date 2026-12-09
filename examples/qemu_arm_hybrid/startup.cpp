// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include <cstdint>
#include <cstring>

extern "C"
{

    extern std::uint32_t _estack;
    extern std::uint32_t _sidata;
    extern std::uint32_t _sdata;
    extern std::uint32_t _edata;
    extern std::uint32_t _sbss;
    extern std::uint32_t _ebss;

    void __libc_init_array();
    int main();

    static inline void semihost_call(std::uint32_t op, const void* arg) noexcept
    {
        register std::uint32_t r0 __asm__("r0") = op;
        register const void* r1 __asm__("r1") = arg;
        __asm__ volatile("bkpt 0xAB" : "+r"(r0) : "r"(r1) : "memory");
    }

    void atlas_arm_puts(const char* s) noexcept
    {
        semihost_call(0x04U, s); // SYS_WRITE0
    }

    [[noreturn]] void atlas_arm_exit(int code) noexcept
    {
        if (code == 0)
        {
            // Standard 32-bit ARM semihosting SYS_EXIT (0x18) with ADP_Stopped_ApplicationExit
            semihost_call(0x18U, reinterpret_cast<const void*>(0x20026U));
        }
        else
        {
            // SYS_EXIT_EXTENDED (0x20) with non-zero exit code
            std::uint32_t params[2] = {0x20026U, static_cast<std::uint32_t>(code)};
            semihost_call(0x20U, params);
            semihost_call(0x18U, reinterpret_cast<const void*>(0x20023U));
        }
        while (true)
        {
        }
    }

    void _exit(int status)
    {
        atlas_arm_exit(status);
    }

    int _kill(int, int)
    {
        return -1;
    }

    int _getpid()
    {
        return 1;
    }

    // Cortex-M4 lacks 64-bit LDREXD/STREXD; provide PRIMASK-guarded 64-bit atomic builtins.
    static inline std::uint32_t irq_save() noexcept
    {
        std::uint32_t primask = 0U;
        __asm__ volatile("mrs %0, primask; cpsid i" : "=r"(primask)::"memory");
        return primask;
    }

    static inline void irq_restore(std::uint32_t primask) noexcept
    {
        __asm__ volatile("msr primask, %0" ::"r"(primask) : "memory");
    }

    std::uint64_t __atomic_load_8(const volatile void* ptr, int) noexcept
    {
        const std::uint32_t pm = irq_save();
        const std::uint64_t val = *static_cast<const volatile std::uint64_t*>(ptr);
        irq_restore(pm);
        return val;
    }

    void __atomic_store_8(volatile void* ptr, std::uint64_t val, int) noexcept
    {
        const std::uint32_t pm = irq_save();
        *static_cast<volatile std::uint64_t*>(ptr) = val;
        irq_restore(pm);
    }

    std::uint64_t __atomic_fetch_add_8(volatile void* ptr, std::uint64_t val, int) noexcept
    {
        const std::uint32_t pm = irq_save();
        auto* p = static_cast<volatile std::uint64_t*>(ptr);
        const std::uint64_t old = *p;
        *p = old + val;
        irq_restore(pm);
        return old;
    }

    bool __atomic_compare_exchange_8(volatile void* ptr, void* expected, std::uint64_t desired,
                                     bool, int, int) noexcept
    {
        const std::uint32_t pm = irq_save();
        auto* p = static_cast<volatile std::uint64_t*>(ptr);
        auto* exp = static_cast<std::uint64_t*>(expected);
        bool ok = false;
        if (*p == *exp)
        {
            *p = desired;
            ok = true;
        }
        else
        {
            *exp = *p;
        }
        irq_restore(pm);
        return ok;
    }

    void Default_Fault_Handler()
    {
        atlas_arm_puts("ARM FAULT!\n");
        atlas_arm_exit(99);
    }

    void Reset_Handler()
    {
        // Enable Cortex-M4 FPU (CP10 + CP11 full access in CPACR 0xE000ED88)
        volatile std::uint32_t* const cpacr =
            reinterpret_cast<volatile std::uint32_t*>(0xE000ED88U);
        *cpacr |= (0xFU << 20U);
        __asm__ volatile("dsb; isb");

        // Copy .data and zero .bss
        const std::size_t data_bytes =
            reinterpret_cast<std::uintptr_t>(&_edata) - reinterpret_cast<std::uintptr_t>(&_sdata);
        std::memcpy(&_sdata, &_sidata, data_bytes);
        const std::size_t bss_bytes =
            reinterpret_cast<std::uintptr_t>(&_ebss) - reinterpret_cast<std::uintptr_t>(&_sbss);
        std::memset(&_sbss, 0, bss_bytes);

        extern void atlas_init_early_heap() noexcept;
        atlas_init_early_heap();
        __libc_init_array();
        const int rc = main();
        atlas_arm_exit(rc);
    }

    __attribute__((section(".isr_vector"), used)) void (*const g_vectors[16])() = {
        reinterpret_cast<void (*)()>(&_estack),
        Reset_Handler,
        Default_Fault_Handler, // NMI
        Default_Fault_Handler, // HardFault
        Default_Fault_Handler, // MemManage
        Default_Fault_Handler, // BusFault
        Default_Fault_Handler, // UsageFault
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        Default_Fault_Handler, // SVCall
        Default_Fault_Handler, // DebugMon
        nullptr,
        Default_Fault_Handler, // PendSV
        Default_Fault_Handler, // SysTick
    };

} // extern "C"
