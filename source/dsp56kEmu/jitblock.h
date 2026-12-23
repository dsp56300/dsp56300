#pragma once

#include "jitcacheentry.h"
#include "jitdspregs.h"
#include "jitdspregpool.h"
#include "jitmem.h"
#include "jitregtracker.h"
#include "jitruntimedata.h"
#include "jitstackhelper.h"
#include "jittypes.h"
#include "jitconfig.h"

#include <functional>
#include <vector>
#include <set>

#include "dsp56kBase/mmuarray.h"

namespace asmjit
{
	inline namespace ASMJIT_ABI_NAMESPACE
	{
		class CodeHolder;
	}
}

namespace dsp56k
{
	struct JitBlockInfo;
	struct JitConfig;

	class DSP;
	class JitBlockChain;
	class JitBlockRuntimeData;
	class JitDspMode;

	class JitBlock final
	{
	public:

		JitBlock(JitEmitter& _a, DSP& _dsp, JitRuntimeData& _runtimeData, JitConfig&& _config);
		~JitBlock();

		// _opCycles receives the cycles of every instruction of the block, a REP together with one run of what it repeats
		static void getInfo(JitBlockInfo& _info, const DSP& _dsp, TWord _pc, const JitConfig& _config, const MmuArray<JitCacheEntry>& _cache, const std::set<TWord>& _volatileP, const std::map<TWord, TWord>& _loopStarts, const std::set<TWord>& _loopEnds, std::vector<TWord>* _opCycles = nullptr);

		// P words that the instruction at _pc takes up in a block. A REP comes with the instruction it repeats, see JitOps::rep_exec
		static TWord getInstructionLength(const DSP& _dsp, TWord _pc);

		bool emit(JitBlockRuntimeData& _rt, JitBlockChain* _chain, TWord _pc, const MmuArray<JitCacheEntry>& _cache, const std::set<TWord>& _volatileP, const std::map<TWord, TWord>& _loopStarts, const std::set<TWord>& _loopEnds, bool _profilingSupport);

		JitEmitter& asm_() { return m_asm; }
		DSP& dsp() { return m_dsp; }
		JitStackHelper& stack() { return m_stack; }
		JitRegpool& gpPool() { return m_gpPool; }
		JitRegpool& xmmPool() { return m_xmmPool; }
		JitDspRegs& regs() { return m_dspRegs; }
		JitDspRegPool& dspRegPool() { return m_dspRegPool; }
		Jitmem& mem() { return m_mem; }
		const JitBlockRuntimeData* currentJitBlockRuntimeData() const { return m_currentJitBlockRuntimeData; }

		operator JitEmitter& ()		{ return m_asm;	}

		// JIT code writes these
		uint32_t& pMemWriteAddress() { return m_runtimeData.m_pMemWriteAddress; }
		uint32_t& pMemWriteValue() { return m_runtimeData.m_pMemWriteValue; }

		void setNextPC(const DspValue& _pc);

		void increaseInstructionCount(const asmjit::Operand& _count);
		void increaseCycleCount(const asmjit::Operand& _count);
		void increaseUint64(const asmjit::Operand& _count, const uint64_t& _target);

		// the instruction that is being generated accesses a peripheral, see emit()
		void onPeripheralAccess() { m_opAccessesPeripherals = true; }

		const JitConfig& getConfig() const { return m_config; }

		AddressingMode getAddressingMode(uint32_t _aguIndex) const;
		const JitDspMode* getMode() const;
		void setMode(JitDspMode* _mode);

		void lockScratch()
		{
			assert(!m_scratchLocked && "scratch reg is already locked");
			m_scratchLocked = true;
		}

		void unlockScratch()
		{
			assert(m_scratchLocked && "scratch reg is not locked");
			m_scratchLocked = false;
		}

		void lockShift()
		{
			assert(!m_shiftLocked && "shift reg is already locked");
			m_shiftLocked = true;
		}

		void unlockShift()
		{
			assert(m_shiftLocked && "shift reg is not locked");
			m_shiftLocked = false;
		}

		void reset(JitConfig&& _config);

		// emit() keeps the registers of a loop from one iteration to the next. It fails if that is not possible
		bool keepsLoopRegs() const { return m_keepLoopRegs; }
		void disableKeepingLoopRegs() { m_keepLoopRegs = false; }

		// A direct jump only reaches children whose code is close, which is not known before the code of a block is placed
		bool hasDirectJumps() const { return m_hasDirectJumps; }
		void disableDirectJumps() { m_directJumps = false; }

		// Code for rare paths, reached through a branch and jumping back by itself. It is emitted once the block has
		// ended with an unconditional exit, so the common path falls straight through without a taken branch.
		void addColdCode(std::function<void()>&& _code) { m_coldCode.push_back(std::move(_code)); }
		void emitColdCode();

	private:
		class JitBlockGenerating
		{
		public:
			JitBlockGenerating(JitBlockRuntimeData& _block);
			~JitBlockGenerating();
		private:
			JitBlockRuntimeData& m_block;
		};

		JitReg64 getJumpTarget(const JitReg64& _dst, const JitBlockRuntimeData* _child) const;

		void jumpToChild(const JitBlockRuntimeData* _child, JitCondCode _cc = JitCondCode::kMaxValue) const;
		void jumpToNextBlock(bool _return, bool _checkModeChange = false);
		void jumpToOneOf(JitCondCode _ccTrue, const JitBlockRuntimeData* _childTrue, const JitBlockRuntimeData* _childFalse) const;

		JitRuntimeData& m_runtimeData;

		JitEmitter& m_asm;
		DSP& m_dsp;
		JitStackHelper m_stack;
		JitRegpool m_xmmPool;
		JitRegpool m_gpPool;
		JitDspRegs m_dspRegs;
		JitDspRegPool m_dspRegPool;
		Jitmem m_mem;
		std::vector<std::function<void()>> m_coldCode;

		JitConfig m_config;
		JitBlockChain* m_chain = nullptr;

		bool m_keepLoopRegs = true;
		bool m_directJumps = true;
		mutable bool m_hasDirectJumps = false;

		bool m_scratchLocked = false;
		bool m_shiftLocked = false;

		JitDspMode* m_mode = nullptr;
		JitBlockRuntimeData* m_currentJitBlockRuntimeData = nullptr;

		std::vector<TWord> m_opCycles;

		// an instruction that accesses a peripheral: where its code starts and how much the block runs before it
		struct PeripheralAccess
		{
			asmjit::BaseNode* cursor;
			TWord instructions;
			TWord cycles;
		};

		std::vector<PeripheralAccess> m_peripheralAccesses;
		bool m_opAccessesPeripherals = false;
	};
}
