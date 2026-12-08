#pragma once

#include "opcodeanalysis.h"
#include "types.h"

namespace dsp56k
{
	struct JitBlockInfo
	{
		enum class TerminationReason
		{
			None,
			ExistingCode,
			PcMax,
			VolatileP,
			WriteLoopRegs,
			Branch,
			PopPC,
			LoopBegin,
			WritePMem,
			LoopEnd,
			InstructionLimit,
			ModeChange,
			WaitInstruction
		};

		enum class Flags
		{
			None				= 0x00,
			WritesSRbeforeRead	= 0x01,
			ModeChange			= 0x02,
			IsLoopBodyBegin		= 0x04,
			IsLoopForever		= 0x08,	// the DO that opened this loop was a DO FOREVER
			BranchAtLoopEnd		= 0x10,	// the loop's last instruction is an unconditional branch
			WritesLA			= 0x20,	// writes LA other than through DO or ENDDO, see Jit::checkLoopEnd
			LoopEndMoved		= 0x40,	// a DO whose loop end in the registry was moved away from its operand by an LA write
			WritesPMemAtLoopEnd	= 0x80,	// ends a loop with an instruction that writes P memory, see Jit::updateRunFunc
		};

		auto hasFlag(const Flags _flag) const
		{
			return flags & static_cast<uint32_t>(_flag);
		}

		void addFlag(const Flags _flag)
		{
			flags |= static_cast<uint32_t>(_flag);
		}

		void reset()
		{
			terminationReason = TerminationReason::None;
			flags = 0;

			pc = 0;
			memSize = 0;
			instructionCount = 0;
			readRegs = RegisterMask::None;
			writtenRegs = RegisterMask::None;
			branchTarget = g_invalidAddress;
			branchIsConditional = false;
			loopBegin = g_invalidAddress;
			loopEnd = g_invalidAddress;

			ccrRead = 0;
			ccrWrite = 0;
			ccrOverwrite = 0;

			isFastInterrupt = false;
		}

		TerminationReason terminationReason = TerminationReason::None;
		uint32_t flags = 0;

		TWord pc = 0;
		TWord memSize = 0;
		TWord instructionCount = 0;
		RegisterMask readRegs = RegisterMask::None;
		RegisterMask writtenRegs = RegisterMask::None;
		TWord branchTarget = g_invalidAddress;
		bool branchIsConditional = false;
		bool isFastInterrupt = false;	// the block starts in the interrupt vector table, see DSP::isVectorAddress
		TWord loopBegin = g_invalidAddress;
		TWord loopEnd = g_invalidAddress;
		uint32_t ccrRead = 0;
		uint32_t ccrWrite = 0;
		uint32_t ccrOverwrite = 0;				// overwrite = written before read, i.e. the previous state is not important
	};
}
