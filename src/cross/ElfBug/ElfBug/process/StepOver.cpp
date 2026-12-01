#include <ElfBug/process/StepOver.h>
#include <ElfBug/process/Process.h>
#include <zydis_wrapper.h>

namespace ElfBug
{
    StepOverKind ClassifyStepOver(const uint8_t* bytes, const size_t n, const uint64_t rip, uint64_t & nextAddr)
    {
        nextAddr = 0;
        if(!bytes || n == 0)
            return StepOverKind::None;

        Zydis zydis(true);
        if(!zydis.Disassemble(rip, bytes, n))
            return StepOverKind::None;

        const uint64_t next = rip + zydis.Size();

        if(zydis.IsCall())
        {
            nextAddr = next;
            return StepOverKind::Call;
        }

        if(zydis.IsRepeated())
        {
            nextAddr = next;
            return StepOverKind::Rep;
        }

        // Single-stepping sets EFLAGS.TF, which the tracee's own pushf would observe.
        switch(zydis.GetId())
        {
        case ZYDIS_MNEMONIC_PUSHF:
        case ZYDIS_MNEMONIC_PUSHFD:
        case ZYDIS_MNEMONIC_PUSHFQ:
            nextAddr = next;
            return StepOverKind::Pushf;
        default:
            break;
        }

        return StepOverKind::None;
    }

    StepOverKind Process::ClassifyStepOverAt(const uint64_t rip, uint64_t & nextAddr) const
    {
        nextAddr = 0;

        uint8_t buffer[MAX_DISASM_BUFFER] = {};
        size_t bytesRead = 0;

        (void)MemRead(rip, buffer, sizeof(buffer), &bytesRead);
        if(bytesRead == 0)
            return StepOverKind::None;

        return ClassifyStepOver(buffer, bytesRead, rip, nextAddr);
    }
}
