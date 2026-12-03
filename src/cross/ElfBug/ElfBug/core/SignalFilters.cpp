#include <ElfBug/core/SignalFilters.h>
#include <csignal>

namespace ElfBug
{
    namespace
    {
        constexpr uint8_t kStopBit = 1;
        constexpr uint8_t kLogBit = 2;
        constexpr uint8_t kPassBit = 4;

        // Reserved by the C library for its own use: glibc takes 32 and 33, musl 32 to 34.
        constexpr int kFirstLibcSignal = 32;
        constexpr int kLastLibcSignal = 34;

        uint8_t pack(const SignalFilter filter)
        {
            return (filter.stop ? kStopBit : 0) | (filter.log ? kLogBit : 0) | (filter.pass ? kPassBit : 0);
        }

        SignalFilter unpack(const uint8_t bits)
        {
            return {(bits & kStopBit) != 0, (bits & kLogBit) != 0, (bits & kPassBit) != 0};
        }
    }

    SignalFilters::SignalFilters()
    {
        Reset();
    }

    bool SignalFilters::Filterable(const int signal)
    {
        return signal >= 1 && signal <= kMaxSignal && signal != SIGKILL && signal != SIGSTOP;
    }

    SignalFilter SignalFilters::Default(const int signal)
    {
        const SignalFilter quiet{false, false, true};
        if(signal >= kFirstLibcSignal && signal <= kLastLibcSignal)
            return quiet;
        switch(signal)
        {
        case SIGCHLD:
        case SIGALRM:
        case SIGVTALRM:
        case SIGPROF:
        case SIGURG:
        case SIGIO:
        case SIGWINCH:
            return quiet;
        default:
            return {};
        }
    }

    SignalFilter SignalFilters::Get(const int signal) const
    {
        if(!Filterable(signal))
            return {};
        return unpack(mFilters[signal].load(std::memory_order_relaxed));
    }

    void SignalFilters::Set(const int signal, const SignalFilter filter)
    {
        if(Filterable(signal))
            mFilters[signal].store(pack(filter), std::memory_order_relaxed);
    }

    void SignalFilters::Reset()
    {
        for(int signal = 1; signal <= kMaxSignal; signal++)
            Set(signal, Default(signal));
    }
}
