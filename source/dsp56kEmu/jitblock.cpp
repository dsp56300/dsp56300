#include "dsp.h"
#include "interrupts.h"
#include "jitemitter.h"
#include "jitblock.h"

#include "jitblockinfo.h"
#include "jitblockruntimedata.h"
#include "jitops.h"
#include "memory.h"
#include "opcodecycles.h"

namespace dsp56k
{
	JitBlock::JitBlock(JitEmitter& _a, DSP& _dsp, JitRuntimeData& _runtimeData, JitConfig&& _config)
	: m_runtimeData(_runtimeData)
	, m_asm(_a)
	, m_dsp(_dsp)
	, m_stack(*this)
	, m_xmmPool({regXMMTempA})
	, m_gpPool(g_regGPTemps)
	, m_dspRegs(*this)
	, m_dspRegPool(*this)
	, m_mem(*this)
	, m_config(std::move(_config))
	{
	}

	JitBlock::~JitBlock() = default;

	TWord JitBlock::getInstructionLength(const DSP& _dsp, const TWord _pc)
	{
		const auto& opcodes = _dsp.opcodes();

		TWord opA, opB;
		_dsp.memory().getOpcode(_pc, opA, opB);

		Instruction instA, instB;
		opcodes.getInstructionTypes(opA, instA, instB);

		const auto length = Opcodes::getOpcodeLength(opA, instA, instB);

		if(!(Opcodes::getFlags(instA, instB) & (OpFlagRepDynamic | OpFlagRepImmediate)))
			return length;

		TWord repA, repB;
		_dsp.memory().getOpcode(_pc + length, repA, repB);

		return length + opcodes.getOpcodeLength(repA);
	}

	void JitBlock::getInfo(JitBlockInfo& _info, const DSP& _dsp, const TWord _pc, const JitConfig& _config, const MmuArray<JitCacheEntry>& _cache, const std::set<TWord>& _volatileP, const std::map<TWord, TWord>& _loopStarts, const std::set<TWord>& _loopEnds, std::vector<TWord>* _opCycles/* = nullptr*/)
	{
		const auto& opcodes = _dsp.opcodes();

		if(_opCycles)
			_opCycles->clear();

		const bool isFastInterrupt = _dsp.isVectorAddress(_pc);

		const TWord pcMax = isFastInterrupt ? (_pc + 2) : _dsp.memory().sizeP();

		bool shouldEmit = true;

		auto& readRegs = _info.readRegs;
		auto& writtenRegs = _info.writtenRegs;

		bool writesSR = false;
		bool readsSR = false;

		auto& numWords = _info.memSize;
		auto& numInstructions = _info.instructionCount;

		auto& terminationReason = _info.terminationReason;

		_info.pc = _pc;
		_info.isFastInterrupt = isFastInterrupt;

		/*	Whether a loop is a DO FOREVER is a property of the DO that opened it, so it can be
			settled here instead of testing SR_FV at runtime on every iteration of every loop. Both
			forever opcodes are fixed 24 bit words with no operand fields, so comparing the word is
			exact.
		*/
		auto isForeverLoop = [&_dsp](const TWord _doPc)
		{
			const auto op = _dsp.memory().get(MemArea_P, _doPc);
			return op == g_opcodes[DoForever].m_mask1 || op == g_opcodes[DorForever].m_mask1;
		};

		/*	A block can end a loop without beginning it, so the opening DO has to be found through
			the loop map rather than at a fixed offset. Loop ends are unique, one begin per end, so
			the first match is the right one.
		*/
		auto markForeverLoopEndingAt = [&](const TWord _loopEnd)
		{
			if(_info.hasFlag(JitBlockInfo::Flags::IsLoopForever))
				return;

			for (const auto& loop : _loopStarts)
			{
				if(loop.second != _loopEnd)
					continue;

				if(isForeverLoop(loop.first))
					_info.addFlag(JitBlockInfo::Flags::IsLoopForever);
				break;
			}
		};

		if(_loopStarts.find(_pc - 2) != _loopStarts.end())
		{
			assert(_pc == hiword(_dsp.regs().ss[_dsp.ssIndex()]).toWord());
			_info.addFlag(JitBlockInfo::Flags::IsLoopBodyBegin);

			// the DO sits immediately in front of the body, which is what the lookup above assumes
			if(isForeverLoop(_pc - 2))
				_info.addFlag(JitBlockInfo::Flags::IsLoopForever);
		}

		/*	There is no useful converse check here. That the top of the system stack holds this PC does
			not make the block a loop body begin, and the three things it would have to be compared
			against drift apart legitimately:

			- the stack is shared by DO, JSR/BSR and interrupts, so its top entry is a loop start only
			  when the last push came from a DO;
			- m_loops is filled when a block containing a DO is COMPILED and dropped again by
			  removeLoop, which a write to the P memory holding that DO triggers;
			- the P memory a loop was built from can be replaced while the loop is still live in LA/LC
			  and on the stack. A host that reloads a DSP program does exactly that: observed with
			  LA=$71a and LC=$8e6 naming a live loop while P:$717-$719 had already been cleared to zero.

			An assertion on the converse used to live here and had already grown a carve-out for PC 0,
			which is the same false positive from an uninitialised stack.
		*/

		// true if any P word in [_begin, _end) belongs to a block already
		auto isExistingCode = [&_cache](const TWord _begin, const TWord _end)
		{
			for(auto pc = _begin; pc < _end && pc < _cache.size(); ++pc)
			{
				if(_cache[pc].block)
					return true;
			}
			return false;
		};

		auto writesM = RegisterMask::None;
		auto readsM = RegisterMask::None;

		while(shouldEmit)
		{
			const auto pc = _pc + numWords;

			if(pc >= pcMax)
			{
				terminationReason = JitBlockInfo::TerminationReason::PcMax;
				break;
			}

			/*	Never overwrite code that already exists, with any word of the instruction. A block can start on what is an
				extension word here, or on the instruction that a REP repeats: code jumped there, or P memory was rewritten
				with that word unchanged, which memWriteP does not report, so the block stayed. Two blocks cannot own one
				word. The first instruction of a block is always clear, JitBlockChain::create makes room for it.
			*/
			if(isExistingCode(pc, pc + getInstructionLength(_dsp, pc)))
			{
				assert(numInstructions && "JitBlockChain::create makes room for the first instruction of a block");
				terminationReason = JitBlockInfo::TerminationReason::ExistingCode;
				break;
			}

			TWord opA;
			TWord opB;
			_dsp.memory().getOpcode(pc, opA, opB);

			Instruction instA, instB;

			opcodes.getInstructionTypes(opA, instA, instB);

			const auto flags = Opcodes::getFlags(instA, instB);

			auto written = RegisterMask::None;
			auto read = RegisterMask::None;

			Opcodes::getRegisters(written, read, opA, instA, instB);

			// A DO loads LA from its own operand and ENDDO restores the enclosing loop's, both agree with the loop registry.
			// Any other LA write can move the end of the running loop, see Jit::checkLoopEnd.
			if(any(written, RegisterMask::LA) && !(flags & OpFlagDo) && instA != Enddo)
				_info.addFlag(JitBlockInfo::Flags::WritesLA);

			/*	JitOps::rep_exec emits the repeated instruction as part of the REP and continues after both,
				so the two have to be scanned as one. Scanned separately, anything that ends a block between
				them - code that already exists at the repeated instruction, a volatile P address, a loop end -
				leaves the block one word short: it runs the REP with its instruction and then continues AT
				the repeated instruction, which runs a second time.
			*/
			TWord repeatedLength = 0;
			TWord repeatedCycles = 0;

			if(flags & (OpFlagRepDynamic | OpFlagRepImmediate))
			{
				const auto pcRepeated = pc + Opcodes::getOpcodeLength(opA, instA, instB);

				TWord repA, repB;
				_dsp.memory().getOpcode(pcRepeated, repA, repB);

				Instruction repInstA, repInstB;
				opcodes.getInstructionTypes(repA, repInstA, repInstB);

				auto repWritten = RegisterMask::None;
				auto repRead = RegisterMask::None;
				Opcodes::getRegisters(repWritten, repRead, repA, repInstA, repInstB);

				written |= repWritten;
				read |= repRead;

				repeatedLength = Opcodes::getOpcodeLength(repA, repInstA, repInstB);
				repeatedCycles = calcCycles(repInstA, repInstB, pcRepeated, repA, _dsp.memory().getBridgedMemoryAddress(), 1);
			}

			const auto writtenM = (written & RegisterMask::M);
			const auto readM = read & RegisterMask::M;

			// a jsr in a fast interrupt modifies the MR because it disables scaling mode bits, loop flag and sixteen-bit arithmetic mode
			if(isFastInterrupt && (written & RegisterMask::SSL) != RegisterMask::None)
				written |= RegisterMask::MR;

			const auto srModeChange = (written & (RegisterMask::EMR | RegisterMask::MR)) != RegisterMask::None;

			if(srModeChange)
			{
				_info.addFlag(JitBlockInfo::Flags::ModeChange);
			}

			if(writtenM != RegisterMask::None)
			{
				writesM |= writtenM;
				_info.addFlag(JitBlockInfo::Flags::ModeChange);
			}
			if(readM != RegisterMask::None)
			{
				const auto readAfterWrite = readM & writesM;
				readsM |= readAfterWrite;
			}

			// while an M register change causes a mode change, we can continue this block as long as that M register is not read in a subsequent instruction
			if((writesM & readsM) != RegisterMask::None)
			{
				if(numInstructions)
				{
					_info.terminationReason = JitBlockInfo::TerminationReason::ModeChange;
					break;
				}
			}

			// for a volatile P address, if you have some code, break now. if not, generate this one op, and then return.
			if (_volatileP.find(pc) != _volatileP.end() || 
				(_volatileP.find(pc+1) != _volatileP.end() && (Opcodes::getOpcodeLength(opA, instA, instB) == 2 || repeatedLength)))
			{
				terminationReason = JitBlockInfo::TerminationReason::VolatileP;
				if (numInstructions)
					break;
				shouldEmit = false;
			}

			const auto isRep = flags & (OpFlagRepDynamic | OpFlagRepImmediate);

			writtenRegs |= written;
			readRegs |= read;

			if ((readRegs & RegisterMask::SR) != RegisterMask::None)
				readsSR = true;

			if ((writtenRegs & RegisterMask::SR) != RegisterMask::None)
				writesSR = true;

			if (writesSR && !readsSR)
				_info.addFlag(JitBlockInfo::Flags::WritesSRbeforeRead);

			numWords += Opcodes::getOpcodeLength(opA, instA, instB);
			++numInstructions;

			if(_opCycles)
				_opCycles->push_back(calcCycles(instA, instB, pc, opA, _dsp.memory().getBridgedMemoryAddress(), 1) + repeatedCycles);

			if(repeatedLength)
			{
				numWords += repeatedLength;
				++numInstructions;
			}

			if(getLoopEndAddr(_info.loopEnd, instA, pc, opB))
			{
				_info.loopBegin = pc;

				// An LA write moved this loop's end in the registry while it ran. Running the DO again loads LA from the
				// operand, and only a check after the block can take that back into the registry.
				const auto it = _loopStarts.find(pc);
				if(it != _loopStarts.end() && it->second != _info.loopEnd)
					_info.addFlag(JitBlockInfo::Flags::LoopEndMoved);
			}

			if(!isRep)
			{
				if(flags & OpFlagBranch)
				{
					terminationReason = JitBlockInfo::TerminationReason::Branch;
					_info.branchTarget = getBranchTarget(instA, opA, opB, pc);
					_info.branchIsConditional = hasField(instA, Field_CCCC) || hasField(instA, Field_bbbbb);

					/*	A call or jump can be the loop's last instruction. The loop-end check further
						down never sees it, because we break here first - so record it now. The block
						still terminates as a Branch, but emit() has to run the loop bookkeeping
						BEFORE the branch executes, the way hardware retires the loop at fetch.
					*/
					if(_config.supportBranchAtLoopEnd && _loopEnds.find(_pc + numWords) != _loopEnds.end())
					{
						// we break out before the loop-end check below, so classify the loop here too
						markForeverLoopEndingAt(_pc + numWords);

						/*	Unconditional only: a conditional branch gets its fall-through chained
							directly to the block at pcLast, which bypasses the loop-back we would
							write into the PC. Such a loop keeps the old, wrong behaviour - say so
							rather than let the next device that enables this find out by itself.
						*/
						if(_info.branchIsConditional)
						{
							LOG("Conditional branch at the end of a DO loop at " << HEX(pc) << ", supportBranchAtLoopEnd does not cover this - the loop will run a single iteration and leave LA/LC on the stack");
							assert(false && "conditional branch at a DO loop end is not supported");
						}
						else
						{
							_info.addFlag(JitBlockInfo::Flags::BranchAtLoopEnd);
						}
					}

					break;
				}
				if(flags & OpFlagPopPC)
				{
					terminationReason = JitBlockInfo::TerminationReason::PopPC;
					break;
				}
				if(any(written, RegisterMask::LA | RegisterMask::LC))
				{
					terminationReason = JitBlockInfo::TerminationReason::WriteLoopRegs;
					break;
				}

				if(flags & OpFlagLoop)
				{
					terminationReason = JitBlockInfo::TerminationReason::LoopBegin;
					break;
				}

				if(instA == Wait)
				{
					terminationReason = JitBlockInfo::TerminationReason::WaitInstruction;
					break;
				}
			}

			const auto writesPMem = writesToPMemory(instA, opA) || writesToPMemory(instB, opA);

			// always terminate block if loop end has reached
			if(_loopEnds.find(_pc + numWords) != _loopEnds.end())
			{
				/*	la only describes the loop the DSP is inside right now, while a block is classified by
					the loop registry, which is what makes the classification position independent. The two
					can legitimately disagree: ENDDO leaves a loop but execution carries on through the
					addresses it covered, so a block ending at that address is compiled with the loop already
					gone. Only check the correspondence when we really are in a loop.

					Still incomplete: do_end restores LF from the stack along with LA/LC, so LF only
					ends up clear when the loop ENDDO left was the outermost one. An ENDDO inside a
					nested loop restores LF=1 and the outer LA, and a block ending at the inner loop's
					end trips this again. The guard narrows the false positive, it does not remove it -
					the real invariant is that la describes this instant while the registry describes
					the block, and the two are allowed to disagree.
				*/
				assert(!(_dsp.regs().sr.var & SR_LF) || (_pc + numWords) == static_cast<TWord>(_dsp.regs().la.var + 1));
				terminationReason = JitBlockInfo::TerminationReason::LoopEnd;
				// The loop end wins over the P write as the reason, but the write still has to be reported
				if(writesPMem)
					_info.addFlag(JitBlockInfo::Flags::WritesPMemAtLoopEnd);
				markForeverLoopEndingAt(_pc + numWords);
				break;
			}

			if(writesPMem)
			{
				terminationReason = JitBlockInfo::TerminationReason::WritePMem;
				break;
			}

			if(srModeChange)
			{
				terminationReason = JitBlockInfo::TerminationReason::ModeChange;
				break;
			}

			// we must NOT prematurely abort the creation of a fast interrupt block
			if(!isRep && !isFastInterrupt && _config.maxInstructionsPerBlock > 0 && numInstructions >= _config.maxInstructionsPerBlock)
			{
				terminationReason = JitBlockInfo::TerminationReason::InstructionLimit;
				break;
			}
		}
	}

	bool JitBlock::emit(JitBlockRuntimeData& _rt, JitBlockChain* _chain, const TWord _pc, const MmuArray<JitCacheEntry>& _cache, const std::set<TWord>& _volatileP, const std::map<TWord, TWord>& _loopStarts, const std::set<TWord>& _loopEnds, bool _profilingSupport)
	{
		JitBlockGenerating generating(_rt);
		m_currentJitBlockRuntimeData = &_rt;

		auto& dspAsm = _rt.m_dspAsm;
		auto& info = _rt.m_info;
		auto& profilingInfo = _rt.m_profilingInfo;
		auto& childAddr = _rt.m_child;

		m_chain = _chain;
		m_coldCode.clear();

		const bool isFastInterrupt = dsp().isVectorAddress(_pc);
		const auto fastInterruptMode = isFastInterrupt ? (m_config.dynamicFastInterrupts ? JitOps::FastInterruptMode::Dynamic : JitOps::FastInterruptMode::Static) : JitOps::FastInterruptMode::None;

		dspAsm.clear();

		// needed so that the dsp register is available
		dspRegPool().makeDspPtr(&m_dsp.getInstructionCounter(), sizeof(uint64_t));

#ifdef HAVE_X86_64
		if constexpr (false)
		{
			const auto skip = m_asm.newLabel();
			RegScratch s(*this);
			m_asm.mov(s, asmjit::Imm(&m_dsp.regs()));
			m_asm.cmp(regDspPtr, s);
			m_asm.jz(skip);
			m_asm.int3();
			m_asm.bind(skip);
		}
#endif

		PushAllUsed pm(*this);

		auto loopBegin = m_asm.newNamedLabel("loopBegin");
		m_asm.bind(loopBegin);

		uint32_t blockFlags = 0;

		getInfo(info, dsp(), _pc, m_config, _cache, _volatileP, _loopStarts, _loopEnds, &m_opCycles);

		const auto pcNext = _pc + info.memSize;

		asmjit::BaseNode* cursorInsertIncreaseInstructionCount = nullptr;	// inserted later
		asmjit::BaseNode* cursorAfterOps = nullptr;
		TWord pMemSize = 0;

		// The register pool may remove the move that was emitted last, code that is inserted behind it would be lost
		auto insertPosition = [this]()
		{
			m_asm.comment("");
			return m_asm.cursor();
		};

		auto emitOps = [&]()
		{
			cursorInsertIncreaseInstructionCount = insertPosition();

			if(fastInterruptMode != JitOps::FastInterruptMode::Static && info.terminationReason != JitBlockInfo::TerminationReason::PopPC)
			{
				if(info.branchTarget == g_invalidAddress || info.branchIsConditional)
				{
					DspValue pc(*this, pcNext, DspValue::Immediate24);
					m_dspRegPool.write(PoolReg::DspPC, pc);
				}
			}

			TWord opA = 0;
			TWord opB = 0;

#if defined(_DEBUG)
			std::string opDisasm;
#endif

			uint32_t opPC = 0;

			uint32_t& ccrRead = info.ccrRead;
			uint32_t& ccrWrite = info.ccrWrite;
			uint32_t& ccrOverwrite = info.ccrOverwrite;

			// counted up per instruction, so that we know how much of the block runs before each of them
			_rt.m_encodedCycles = 0;
			_rt.m_encodedInstructionCount = 0;

			pMemSize = 0;
			size_t opIndex = 0;
			m_peripheralAccesses.clear();

			while(pMemSize < info.memSize)
			{
				opPC = _pc + pMemSize;

				const PeripheralAccess opStart{insertPosition(), _rt.m_encodedInstructionCount, _rt.m_encodedCycles};
				m_opAccessesPeripherals = false;

				m_dsp.memory().getOpcode(opPC, opA, opB);

#if defined(_DEBUG)
				m_dsp.disassembler().disassemble(opDisasm, opA, opB, 0, 0, 0);
	//			LOG(HEX(pc) << ": " << opDisasm);

				{
					Instruction instA, instB;
					m_dsp.opcodes().getInstructionTypes(opA, instA, instB);
					const auto& oi = g_opcodes[instA];

					if(oi.flag(OpFlagRepImmediate) || oi.flag(OpFlagRepDynamic))
					{
						std::string repInst;
						m_dsp.disassembler().disassemble(repInst, opB, 0, 0, 0, 0);
						opDisasm += '\n' + repInst;
	//					LOG("REP:" << opDisasm);
					}
				}

				dspAsm += opDisasm + '\n';
				m_asm.comment(("DSPasm: " + opDisasm).c_str());
#endif

				if(_profilingSupport)
				{
					const auto labelBegin = m_asm.newLabel();
					const auto labelEnd = m_asm.newLabel();

					m_asm.bind(labelBegin);

					const JitBlockRuntimeData::InstructionProfilingInfo pi{ opPC, opA, opB, 0, 1, labelBegin, labelEnd, 0, 0, std::string()};
					profilingInfo.emplace_back(pi);
				}

				JitOps ops(*this, _rt, fastInterruptMode);

				/*	A call as the loop's last instruction: hardware retires the loop at fetch, so the
					return address it pushes is already the loop start (or, on the last iteration, the
					instruction after the loop). Emit that bookkeeping BEFORE the branch and make its
					push take the PC register, rather than trying to rewrite the pushed entry after the
					fact - the call's own frame would be sitting on top of the DO's by then.
				*/
				if(info.hasFlag(JitBlockInfo::Flags::BranchAtLoopEnd))
				{
					Instruction lastA, lastB;
					m_dsp.opcodes().getInstructionTypes(opA, lastA, lastB);
					const auto opLen = Opcodes::getOpcodeLength(opA, lastA, lastB);

					if(pMemSize + opLen == info.memSize)
					{
						ops.emitLoopEndBeforeBranch(info.hasFlag(JitBlockInfo::Flags::IsLoopBodyBegin) != 0,
							info.hasFlag(JitBlockInfo::Flags::IsLoopForever) != 0, _pc, opPC + opLen);
						ops.setPushPCFromReg(true);
					}
				}

				if (m_config.splitOpsByNops)	m_asm.nop();
				ops.emit(opPC, opA, opB);
				if (m_config.splitOpsByNops)	m_asm.nop();

				if (_profilingSupport)
				{
					auto& pi = profilingInfo.back();

					pi.opLen = ops.getOpSize();

					const auto& oi = g_opcodes[ops.getInstruction()];

					if(oi.flag(OpFlagRepImmediate) || oi.flag(OpFlagRepDynamic))
						pi.lineCount++;

					m_asm.bind(pi.labelAfter);
				}

				blockFlags |= ops.getResultFlags();

				if(m_opAccessesPeripherals)
					m_peripheralAccesses.push_back(opStart);

				_rt.m_singleOpWordA = opA;
				_rt.m_singleOpWordB = opB;

				pMemSize += ops.getOpSize();
				++_rt.m_encodedInstructionCount;
				_rt.m_encodedCycles += m_opCycles[opIndex++];

				_rt.m_lastOpSize = ops.getOpSize();

				ccrRead |= ops.getCCRRead();
				const auto ccrW = ops.getCCRWritten();
				const auto ccrO = ccrW & ~ccrRead;	// overwrites are writes that have no reads beforehand, i.e. any previous state is discarded

				ccrWrite |= ccrW;
				ccrOverwrite |= ccrO;
			}

			assert(opIndex == m_opCycles.size());
			assert(_rt.getEncodedCycleCount() >= _rt.getEncodedInstructionCount());

			cursorAfterOps = insertPosition();
		};

		emitOps();

		if (info.terminationReason == JitBlockInfo::TerminationReason::PopPC)
			blockFlags |= JitOps::PopPC;

		const auto isLoopStart = info.hasFlag(JitBlockInfo::Flags::IsLoopBodyBegin);
		const auto isLoopEnd = info.terminationReason == JitBlockInfo::TerminationReason::LoopEnd;
		// A P write is reported after the block returns and only the last address is kept, and a block is compiled for the
		// addressing and SR modes at its start and switches to code for a changed mode only after it returns, so a loop
		// that writes P memory, an Mn or the MR must not iterate inside the block
		const auto isLoopBody = isLoopStart && isLoopEnd && !info.hasFlag(JitBlockInfo::Flags::WritesPMemAtLoopEnd) && !info.hasFlag(JitBlockInfo::Flags::ModeChange);
		const auto isLoopForever = info.hasFlag(JitBlockInfo::Flags::IsLoopForever) != 0;

		bool childIsConditional = false;

		JitBlockRuntimeData* child = nullptr;
		JitBlockRuntimeData* nonBranchChild = nullptr;

		const auto pcFirst = _rt.getInfo().pc;

		if(_chain)
		{
			// A branch at an interrupt vector leaves the interrupt for its target, DSP::execInterrupt has to see where it went.
			// Linked, the target would run as part of the interrupt, and the interrupted PC be restored afterwards. A call is
			// not linked anyway: it forms a long interrupt, which changes the mode
			if(info.terminationReason == JitBlockInfo::TerminationReason::Branch && !info.hasFlag(JitBlockInfo::Flags::ModeChange) && !isFastInterrupt)
			{
				// if the last instruction of a JIT block is a branch to an address known at compile time, and this branch is fixed, i.e. is not dependent
				// on a condition: Store that address to be able to call the next JIT block from the current block without having to have a transition to the C++ code

				const auto branchTarget = info.branchTarget;

				if (branchTarget != g_invalidAddress)
				{
					// A branch out of P memory - back into a bootstrap ROM that is not emulated, which a device then stands
					// in for - is fine as long as blocks are not linked: getChildBlock() does not look at the target then
					assert(branchTarget == g_dynamicAddress || branchTarget < m_dsp.memory().sizeP() || !m_config.linkJitBlocks);

					const auto pcLast = pcFirst + pMemSize;

					childIsConditional = info.branchIsConditional;

					if (branchTarget == g_dynamicAddress)
					{
						childAddr = g_dynamicAddress;
					}
					// do not branch into ourselves
					else if (branchTarget < pcFirst || branchTarget >= pcLast)
					{
						child = _chain->getChildBlock(&_rt, branchTarget);

						if (child)
						{
							assert(child->getFunc());

							child->addParent(pcFirst);
							childAddr = branchTarget;

							if (childIsConditional)
							{
								nonBranchChild = _chain->getChildBlock(&_rt, pcLast);
								if (nonBranchChild)
								{
									nonBranchChild->addParent(pcFirst);
									_rt.m_nonBranchChild = pcLast;
								}
							}
						}
					}
				}
			}
			else if(!isLoopBody)
			{
				if ((info.terminationReason == JitBlockInfo::TerminationReason::ExistingCode || info.terminationReason == JitBlockInfo::TerminationReason::VolatileP))
				{
					if(!isFastInterrupt && !blockFlags && !isLoopEnd)
					{
						nonBranchChild = _chain->getChildBlock(&_rt, pcNext, false);
						if(nonBranchChild)
						{
							childAddr = pcNext;
							nonBranchChild->addParent(pcFirst);
						}
					}
				}
			}
		}

		/*	A block adds the instructions and cycles that it runs when it starts. An instruction that accesses a peripheral
			lets the peripherals catch up first (Jitmem::execPeripheralsWithinBlock), and for that the counts have to be
			exact when it runs. In a block that has such instructions, the counts are added in pieces instead: each one
			right before such an instruction, and the rest after the last instruction of the block.
		*/
		auto addCounts = [this](asmjit::BaseNode* _cursor, const TWord _instructions, const TWord _cycles)
		{
			m_asm.setCursor(_cursor);
#ifdef HAVE_ARM64
			if(_instructions <= 0xfff && _cycles <= 0xfff)
			{
				static_assert(sizeof(m_dsp.getCycles()) == sizeof(uint64_t));
				assert(&m_dsp.getCycles() == &m_dsp.getInstructionCounter() + 1);

				const auto ptr = dspRegPool().makeDspPtr(&m_dsp.getInstructionCounter(), sizeof(uint64_t));
				const RegScratch instructions(*this);
				const RegGP cycles(*this);
				m_asm.ldp(r64(instructions), r64(cycles), ptr);
				m_asm.add(r64(instructions), r64(instructions), asmjit::Imm(_instructions));
				m_asm.add(r64(cycles), r64(cycles), asmjit::Imm(_cycles));
				m_asm.stp(r64(instructions), r64(cycles), ptr);
				return;
			}
#endif
			increaseInstructionCount(asmjit::Imm(_instructions));
			increaseCycleCount(asmjit::Imm(_cycles));
		};

		auto emitCounts = [&]()
		{
			TWord countedInstructions = 0;
			TWord countedCycles = 0;

			for (const auto& access : m_peripheralAccesses)
			{
				if(access.instructions == countedInstructions)
					continue;

				addCounts(access.cursor, access.instructions - countedInstructions, access.cycles - countedCycles);

				countedInstructions = access.instructions;
				countedCycles = access.cycles;
			}

			addCounts(m_peripheralAccesses.empty() ? cursorInsertIncreaseInstructionCount : cursorAfterOps,
				_rt.getEncodedInstructionCount() - countedInstructions, _rt.getEncodedCycleCount() - countedCycles);

			m_asm.setCursor(m_asm.lastNode());
		};

		emitCounts();

		auto jumpIfLoop = [&](const asmjit::Label& _ifTrue, const JitReg32& _regPC, const JitReg32& _regLC, const JitReg32& _temp)
		{
			if (!isLoopBody)
				return false;

			/*	A DO FOREVER has no loop counter, so there is nothing to bound the in-block jump
				with - maxDoIterations tests LC and LC never moves. Such a block would spin without
				ever returning to the dispatcher and interrupts and peripherals would starve, so
				leave the block every iteration instead. Decided when the block is compiled, so an
				ordinary counted DO pays nothing for it.
			*/
			if (isLoopForever)
				return false;

			const SkipLabel skip(m_asm);

			if(m_config.maxDoIterations)
			{
				assert(asmjit::Support::isPowerOf2(m_config.maxDoIterations));
				m_asm.test_(_regLC, asmjit::Imm(m_config.maxDoIterations-1));
				m_asm.jz(skip);
			}

			// while an interrupt is queued, leave at this iteration boundary and let the dispatcher take it
			if(m_config.doLoopExitOnPendingInterrupt)
			{
				const auto* execInterrupts = asmjit::func_as_ptr(&dspExecInterrupts);
				const RegGP func(*this);
#ifdef HAVE_ARM64
				const RegGP expected(*this);
				m_asm.mov(r64(func), m_mem.makePtr(r64(func), &m_dsp.getInterruptFunc(), sizeof(uint64_t)));
				m_asm.mov(r64(expected), asmjit::Imm(execInterrupts));
				m_asm.cmp(r64(func), r64(expected));
#else
				m_asm.mov(r64(func), asmjit::Imm(execInterrupts));
				m_asm.cmp(m_dspRegPool.makeDspPtr(&m_dsp.getInterruptFunc(), sizeof(uint64_t)), r64(func));
#endif
				m_asm.jz(skip);
			}

#ifdef HAVE_ARM64
			RegGP temp(*this, false);
			JitReg32 t;
			if(_temp.isValid())
			{
				t = _temp;
			}
			else
			{
				temp.acquire();
				t = r32(temp);
			}
			m_asm.mov(t, asmjit::Imm(pcFirst));
			m_asm.cmp(_regPC, t);
#else
			m_asm.cmp(_regPC, asmjit::Imm(pcFirst));
#endif
			m_asm.jz(_ifTrue);
			return true;
		};

		auto profileBegin = [&](const std::string& _name)
		{
			if(!_profilingSupport)
				return asmjit::Label();

			const auto labelBegin = m_asm.newLabel();
			const auto labelEnd = m_asm.newLabel();

			m_asm.bind(labelBegin);

			const JitBlockRuntimeData::InstructionProfilingInfo pi{ g_invalidAddress, 0, 0, 0, 1, labelBegin, labelEnd, 0, 0, _name};
			profilingInfo.emplace_back(pi);

			return labelEnd;
		};

		auto profileEnd = [&](const asmjit::Label& l)
		{
			if(l.isValid())
				m_asm.bind(l);
		};

		auto emitLoopEnd = [&]()
		{
			auto pl = profileBegin("loop");

			const auto skip = m_asm.newLabel();
			const auto enddo = m_asm.newLabel();

			JitOps ops(*this, _rt, fastInterruptMode);

			// It is important that this code does not allocate any temp registers inside the branches. thefore, we prewarm everything
			RegGP temp(*this);

			const auto& sr = r32(m_dspRegPool.get(PoolReg::DspSR, true, true));
			const auto& la = r32(m_dspRegPool.get(PoolReg::DspLA, true, true));
			const auto& lc = r32(m_dspRegPool.get(PoolReg::DspLC, true, true));

			m_dspRegPool.lock(PoolReg::DspSR);
			m_dspRegPool.lock(PoolReg::DspLA);
			m_dspRegPool.lock(PoolReg::DspLC);

			DSPReg pc(*this, PoolReg::DspPC, true, true);

			ops.jumpIfNotLoopEnd(skip, sr, la, r32(temp), pcNext);

			/*	A DO FOREVER never ends on the loop counter - it does not even load one - and is
				left only by ENDDO. Which kind of loop this is was settled when the block was
				compiled, so a counted DO emits exactly what it always did.
			*/
			if(!isLoopForever)
			{
				m_asm.cmp(lc, asmjit::Imm(1));
				m_asm.jle(enddo);
				m_asm.dec(lc);
			}

			if(isLoopBody)
			{
				m_asm.mov(r32(pc), asmjit::Imm(pcFirst));
			}
			else
			{
				const auto ss = r64(pc);
				m_dspRegs.getSS(ss);				// note: not calling getSSH as it will dec the SP
				m_asm.shr(ss, asmjit::Imm(24));
			}
			m_asm.jmp(skip);

			m_asm.bind(enddo);
			ops.do_end(temp);

			m_asm.bind(skip);

			m_dspRegPool.unlock(PoolReg::DspSR);
			m_dspRegPool.unlock(PoolReg::DspLA);
			m_dspRegPool.unlock(PoolReg::DspLC);

			profileEnd(pl);
		};

		if(isLoopEnd)
			emitLoopEnd();

		// We skip to update dirty CCRs if we are running a loop and the loop has not yet ended.
		// Be sure to not skip CCR updates if the loop itself reads the SR before it has written to it
		const auto canSkipCcrInLoop = info.hasFlag(JitBlockInfo::Flags::WritesSRbeforeRead) || (info.readRegs & RegisterMask::SR) == RegisterMask::None;

		bool loopRegsKept = false;

#ifdef HAVE_ARM64
		/*	The code up to here has run the first iteration of a loop and loaded the registers that the loop uses. Emit the
			loop once more, starting with the registers where they are now, and iterate in that copy: it goes back to its start
			without storing and loading them. The registers are stored when the loop is left, as nothing looks at them before.
		*/
		if(isLoopBody && !isLoopForever && m_keepLoopRegs && !_profilingSupport && !m_config.doLoopExitOnPendingInterrupt)
		{
			auto updateCcrInLoop = [&]()
			{
				if(canSkipCcrInLoop || !m_dspRegs.ccrDirtyFlags())
					return;
				JitOps op(*this, _rt, fastInterruptMode);
				op.updateDirtyCCR(m_dspRegs.ccrDirtyFlags());
			};

			// jumps to _leave unless the loop goes on, which it does by jumping to _again if that is valid
			auto leaveLoop = [&](const asmjit::Label& _leave, const asmjit::Label& _again, JitDspRegPool::State& _state)
			{
				const auto regPC = r32(m_dspRegPool.get(PoolReg::DspPC, true, false));
				const auto regLC = r32(m_dspRegPool.get(PoolReg::DspLC, true, false));

				if(!m_dspRegPool.getState(_state))
					return false;

				if(m_config.maxDoIterations)
				{
					m_asm.test_(regLC, asmjit::Imm(m_config.maxDoIterations-1));
					m_asm.jz(_leave);
				}

				const RegGP temp(*this);
				m_asm.mov(r32(temp), asmjit::Imm(pcFirst));
				m_asm.cmp(regPC, r32(temp));
				if(_again.isValid())
					m_asm.jz(_again);
				else
					m_asm.jnz(_leave);
				return true;
			};

			const auto loopTop = m_asm.newLabel();
			const auto leaveFirst = m_asm.newLabel();
			const auto loopExit = m_asm.newLabel();

			JitDspRegPool::State first, again;

			updateCcrInLoop();
			const auto ccrDirtyFirst = m_dspRegs.ccrDirtyFlags();

			if(!leaveLoop(leaveFirst, {}, first))
				return false;

			// The copy is only entered at the start of the loop, which means that the first iteration has found LF set and LA
			// at the end of this block, and that LC is not zero. If the loop does not write them, it does not need to look again
			const auto isPlainLoop = !any(info.writtenRegs, RegisterMask::LA | RegisterMask::LC);

			// LC tells how many iterations the copy will run. Nothing but a peripheral access looks at the counts before it is left
			const auto countOnce = isPlainLoop && m_peripheralAccesses.empty();

			if(countOnce)
			{
				const auto ptr = dspRegPool().makeDspPtr(&m_dsp.getInstructionCounter(), sizeof(uint64_t));
				const RegScratch instructions(*this);
				const RegGP cycles(*this);
				const RegGP iterations(*this);
				const RegGP factor(*this);

				const auto lc = r32(m_dspRegPool.get(PoolReg::DspLC, true, false));

				if(m_config.maxDoIterations)
					m_asm.and_(r32(iterations), lc, asmjit::Imm(m_config.maxDoIterations - 1));
				else
					m_asm.mov(r32(iterations), lc);

				m_asm.ldp(r64(instructions), r64(cycles), ptr);
				m_asm.mov(r32(factor), asmjit::Imm(_rt.getEncodedInstructionCount()));
				m_asm.madd(r64(instructions), r64(iterations), r64(factor), r64(instructions));
				m_asm.mov(r32(factor), asmjit::Imm(_rt.getEncodedCycleCount()));
				m_asm.madd(r64(cycles), r64(iterations), r64(factor), r64(cycles));
				m_asm.stp(r64(instructions), r64(cycles), ptr);
			}

			m_asm.bind(loopTop);
			m_dspRegs.ccrDirtyFlags() = static_cast<CCRMask>(0);

			emitOps();
			if(!countOnce)
				emitCounts();
			if(!isPlainLoop)
				emitLoopEnd();
			updateCcrInLoop();

			// the usual case is that every register ends up where it was
			JitDspRegPool::State end;
			m_dspRegPool.get(PoolReg::DspPC, true, false);
			m_dspRegPool.get(PoolReg::DspLC, true, false);

			if(!m_dspRegPool.getState(end) || !JitDspRegPool::holdSameRegs(first, end) || m_dspRegs.ccrDirtyFlags() != ccrDirtyFirst)
				return false;

			const auto needsMoves = m_dspRegPool.moveRegs(end, first, true) != 0;

			if(isPlainLoop)
			{
				const RegGP temp(*this);

				m_dspRegPool.get(PoolReg::DspSR, true, true);
				m_dspRegPool.get(PoolReg::DspLA, true, true);
				const auto regPC = r32(m_dspRegPool.get(PoolReg::DspPC, true, true));
				const auto regLC = r32(m_dspRegPool.get(PoolReg::DspLC, true, true));

				if(!m_dspRegPool.getState(again))
					return false;

				const auto leave = m_asm.newLabel();
				const auto stay = m_asm.newLabel();

				// a count that has reached zero is a multiple of maxDoIterations, too
				m_asm.sub(regLC, regLC, asmjit::Imm(1));
				if(m_config.maxDoIterations)
				{
					m_asm.test_(regLC, asmjit::Imm(m_config.maxDoIterations - 1));
					if(needsMoves)
						m_asm.jz(leave);
					else
						m_asm.jnz(loopTop);
				}
				else if(needsMoves)
				{
					m_asm.cbz(regLC, leave);
				}
				else
				{
					m_asm.cbnz(regLC, loopTop);
				}

				if(needsMoves)
				{
					m_dspRegPool.moveRegs(again, first);
					m_asm.jmp(loopTop);
					m_asm.bind(leave);
				}

				m_asm.cbnz(regLC, stay);
				m_asm.mov(regPC, asmjit::Imm(pcNext));
				JitOps(*this, _rt, fastInterruptMode).do_end(temp);
				m_asm.jmp(loopExit);
				m_asm.bind(stay);
				m_asm.mov(regPC, asmjit::Imm(pcFirst));
			}
			else if(!leaveLoop(loopExit, needsMoves ? asmjit::Label() : loopTop, again))
				return false;

			if(needsMoves && !isPlainLoop)
			{
				m_dspRegPool.moveRegs(again, first);
				m_asm.jmp(loopTop);
			}

			m_asm.bind(loopExit);

			addColdCode([this, first, again, leaveFirst, loopExit]()
			{
				m_asm.bind(leaveFirst);
				m_dspRegPool.moveRegs(first, again);
				m_asm.jmp(loopExit);
			});

			loopRegsKept = true;
		}
#endif

		auto ccrDirty = m_dspRegs.ccrDirtyFlags();

		if(ccrDirty)
		{
			// we can omit CCR updates for all CCR bits that are overwritten by child blocks
			uint32_t ccrOverwritten = 0;
			if(child)
			{
				ccrOverwritten = child->getInfo().ccrOverwrite;
				if(nonBranchChild)
					ccrOverwritten &= nonBranchChild->getInfo().ccrOverwrite;
			}
			else if(nonBranchChild)
			{
				ccrOverwritten = nonBranchChild->getInfo().ccrOverwrite;
			}

			ccrDirty = static_cast<CCRMask>(ccrDirty & ~ccrOverwritten);

			if(ccrDirty)
			{
				auto pl = profileBegin("ccrUpdate");

				asmjit::Label skipCCRupdate = m_asm.newLabel();

				if(isLoopBody && !loopRegsKept && canSkipCcrInLoop)
				{
					jumpIfLoop(skipCCRupdate, 
						r32(m_dspRegPool.get(PoolReg::DspPC, true, false)), 
						r32(m_dspRegPool.get(PoolReg::DspLC, true, false)), 
						JitReg32()
						);
				}

				JitOps op(*this, _rt, fastInterruptMode);

				op.updateDirtyCCR(ccrDirty);

				m_asm.bind(skipCCRupdate);

				profileEnd(pl);
			}
		}

		auto pl = profileBegin("release");

		RegScratch scratch(*this, false);

		JitReg32 regPC;

		if((child && childIsConditional) || (isLoopBody && !loopRegsKept))
		{
			regPC = r32(m_dspRegPool.get(PoolReg::DspPC, true, false));

			// we can keep our PC reg if its volatile. If It's not, it will be destroyed on stack.popAll() below => we need to copy it to a safe place
			// Also, we need to make sure that our PC reg is not the first function argument because we replace it with the Jit*
			if(JitStackHelper::blockMustPreserve(regPC) || r64(regPC) == g_funcArgGPs[0])
			{
				scratch.acquire();
				asm_().mov(r32(scratch), regPC);
				regPC = r32(scratch);
			}
		}

		JitReg32 regLC;
		RegGP tempLC(*this, false);

		if(isLoopBody && !loopRegsKept && m_config.maxDoIterations)
		{
			regLC = r32(m_dspRegPool.get(PoolReg::DspLC, true, false));

			// Basically the same rules that we use for the PC reg above apply to LC too:
			// we can keep our LC reg if its volatile. If It's not, it will be destroyed on stack.popAll() below => we need to copy it to a safe place
			// Also, we need to make sure that our LC reg is not the first function argument because we replace it with the Jit*
			if(JitStackHelper::blockMustPreserve(regLC) || r64(regLC) == g_funcArgGPs[0])
			{
				std::vector<RegGP> temps;

				// acquire a temp that is volatile
				while(!m_gpPool.empty())
				{
					temps.emplace_back(*this);
					if(JitStackHelper::blockMustPreserve(temps.back()))
						continue;

					tempLC = std::move(temps.back());
					temps.clear();
					break;
				}

				assert(tempLC.isValid());
				assert(!JitStackHelper::blockMustPreserve(tempLC));

				asm_().mov(r32(tempLC), regLC);
				regLC = r32(tempLC);
			}
		}

		// The PC in memory is only ever observed after returning to C++. If every exit of this block transfers to a
		// child, and those children leave a correct PC behind, our own store is dead and can be dropped.
		// The conditional-child-without-nonBranchChild case falls through to a ret() below, so it does not qualify.
		// Children are always fully generated blocks (circular references yield nullptr), so this induction terminates,
		// and a parent is invalidated whenever a child is, so the flag cannot go stale.
		const auto exitsOnlyToChildren = child ? (!childIsConditional || nonBranchChild != nullptr) : (nonBranchChild != nullptr);

		const auto childrenEstablishPc = exitsOnlyToChildren
			&& (!child || child->establishesPc())
			&& (!nonBranchChild || nonBranchChild->establishesPc());

		const auto pcWritten = m_dspRegPool.isWritten(PoolReg::DspPC);

		if(pcWritten && childrenEstablishPc)
			m_dspRegPool.discardWritten(PoolReg::DspPC);

		_rt.setEstablishesPc(pcWritten || childrenEstablishPc);

		m_dspRegPool.releaseAll();

		pm.end();

		if(!loopRegsKept)
			jumpIfLoop(loopBegin, regPC, regLC, regLC);

		m_stack.popAll();

		m_stack.reset();

		profileEnd(pl);

		asmjit::Label lj;

		if(child || nonBranchChild)
		{
			lj = profileBegin("jump");
		}

		if (child)
		{
			if (childIsConditional)
			{
				// we need to check if the PC has been set to the target address
#ifdef HAVE_ARM64
				auto regTempImm = r32((regPC == r32(g_funcArgGPs[1])) ? g_funcArgGPs[2] : g_funcArgGPs[1]);
				m_asm.mov(regTempImm, asmjit::Imm(childAddr));
				m_asm.cmp(regPC, regTempImm);
#else
				m_asm.cmp(regPC, asmjit::Imm(childAddr));
#endif

				if (nonBranchChild)
				{
					jumpToOneOf(JitCondCode::kZero, child, nonBranchChild);
				}
				else
				{
					jumpToChild(child, JitCondCode::kZero);
					jumpToNextBlock(isFastInterrupt || !_chain);
				}
			}
			else
			{
				jumpToChild(child);
			}
		}
		else if(nonBranchChild)
		{
			jumpToChild(nonBranchChild);
		}
		else
		{
			jumpToNextBlock(isFastInterrupt || !_chain, Jit::checksModeChange(info));
		}

		profileEnd(lj);

		// every path above ends in an unconditional exit, so nothing falls into the out-of-line code
		emitColdCode();

		m_currentJitBlockRuntimeData = nullptr;
		return true;
	}

	void JitBlock::setNextPC(const DspValue& _pc)
	{
		m_dspRegPool.write(PoolReg::DspPC, _pc);
	}

	void JitBlock::increaseInstructionCount(const asmjit::Operand& _count)
	{
		increaseUint64(_count, m_dsp.getInstructionCounter());
	}

	void JitBlock::increaseCycleCount(const asmjit::Operand& _count)
	{
		increaseUint64(_count, m_dsp.getCycles());
	}

	void JitBlock::increaseUint64(const asmjit::Operand& _count, const uint64_t& _target)
	{
		const auto ptr = dspRegPool().makeDspPtr(&_target, sizeof(uint64_t));

#ifdef HAVE_ARM64
		const RegScratch scratch(*this);
		const auto r = r64(scratch);
		m_asm.ldr(r, ptr);
		if (_count.isImm())
		{
			// for rep loops, it is possible that the immediate exceeds 12 bits
			const auto& imm = _count.as<asmjit::Imm>();
			if(imm.value() > 0xfff)
			{
				assert(imm.value() <= 0xffffff);
				m_asm.add(r, r, asmjit::Imm(imm.value() & 0x000fff));
				m_asm.add(r, r, asmjit::Imm(imm.value() & 0xfff000));
			}
			else
			{
				m_asm.add(r, r, imm);
			}
		}
		else
		{
			m_asm.add(r, r, r64(_count.as<JitRegGP>()));
		}
		m_asm.str(r, ptr);
#else
		if(_count.isImm())
		{
			m_asm.add(ptr, _count.as<asmjit::Imm>());
		}
		else
		{
			m_asm.add(ptr, r64(_count.as<JitRegGP>()));
		}
#endif
	}

	AddressingMode JitBlock::getAddressingMode(const uint32_t _aguIndex) const
	{
		const auto* mode = getMode();
		return mode ? mode->getAddressingMode(_aguIndex) : AddressingMode::Unknown;
	}

	const JitDspMode* JitBlock::getMode() const
	{
		return m_chain ? &m_chain->getMode() : m_mode;
	}

	void JitBlock::setMode(JitDspMode* _mode)
	{
		m_mode = _mode;
	}

	void JitBlock::reset(JitConfig&& _config)
	{
		m_config = std::move(_config);
		m_stack.reset();
		m_xmmPool.reset({regXMMTempA});
		m_gpPool.reset(g_regGPTemps);
		m_dspRegs.reset();
		m_dspRegPool.reset();
		m_keepLoopRegs = true;
		m_directJumps = true;
		m_hasDirectJumps = false;
		m_scratchLocked = false;
		m_shiftLocked = false;
		m_coldCode.clear();
	}

	void JitBlock::emitColdCode()
	{
		for(const auto& code : m_coldCode)
			code();
		m_coldCode.clear();
	}

	JitBlock::JitBlockGenerating::JitBlockGenerating(JitBlockRuntimeData& _block): m_block(_block)
	{
		_block.setGenerating(true);
	}

	JitBlock::JitBlockGenerating::~JitBlockGenerating()
	{
		m_block.setGenerating(false);
	}

	JitReg64 JitBlock::getJumpTarget(const JitReg64& _dst, const JitBlockRuntimeData* _child) const
	{
		auto* p = asmjit::func_as_ptr(_child->getFunc());
		const auto addr = reinterpret_cast<uint64_t>(p);

		if(const auto offset = Jitmem::pointerOffset(p, &m_dsp.regs()))
			m_asm.lea_(_dst, regDspPtr, offset);
		else
			m_asm.mov(_dst, asmjit::Imm(addr));

		return _dst;
	}

	void JitBlock::jumpToChild(const JitBlockRuntimeData* _child, const JitCondCode _cc/* = JitCondCode::kMaxValue*/) const
	{
#ifdef HAVE_ARM64
		if(m_directJumps)
		{
			m_hasDirectJumps = true;

			const auto skip = m_asm.newLabel();
			if(_cc != JitCondCode::kMaxValue)
				m_asm.b(JitOps::reverseCC(_cc), skip);
			m_asm.b(asmjit::Imm(asmjit::func_as_ptr(_child->getFunc())));
			m_asm.bind(skip);
			return;
		}
#endif
		const auto tempReg = r64(g_funcArgGPs[1]);

		auto initTemp = [this, &tempReg, &_child]
		{
			return getJumpTarget(tempReg, _child);
		};

		auto temp = initTemp();

		if(_cc == JitCondCode::kMaxValue)
		{
#ifdef HAVE_ARM64
			m_asm.br(temp);
#else
			m_asm.jmp(temp);
#endif
		}
		else
		{
			// neither x86 nor ARM have a conditional jump to register
			const auto l = m_asm.newLabel();
			const auto cc = JitOps::reverseCC(_cc);

#ifdef HAVE_ARM64
			m_asm.b(cc, l);
			m_asm.br(temp);
#else
			m_asm.j(cc, l);
			m_asm.jmp(temp);
#endif
			m_asm.bind(l);
		}
	}

	/*	Does what the trampoline does between two blocks: let the peripherals and interrupts run if there is something to do,
		then jump to the block at the PC. The processor learns where a jump goes by the address of the jump, so every block
		needs one of its own: a shared one is mispredicted most of the time.
	*/
	void JitBlock::jumpToNextBlock(const bool _return, [[maybe_unused]] const bool _checkModeChange/* = false*/)
	{
#ifdef HAVE_ARM64
		if(!_return)
		{
			const auto returnAddress = JitReg64(30);

			if(_checkModeChange)
			{
				m_asm.push(returnAddress);
				m_asm.mov(r64(g_funcArgGPs[0]), regDspPtr);
				m_asm.call(asmjit::func_as_ptr(&Jit::callCheckModeChange));
				m_asm.pop(returnAddress);
			}

			const auto dspPtr = [this](const auto& _member, const size_t _size)
			{
				return Jitmem::makeRelativePtr(&_member, &m_dsp.regs(), regDspPtr, static_cast<uint32_t>(_size));
			};

			const auto arg0 = r64(g_funcArgGPs[0]);
			const auto arg1 = r64(g_funcArgGPs[1]);
			const auto func = r64(g_funcArgGPs[2]);

			const auto somethingToDo = m_asm.newLabel();
			const auto next = m_asm.newLabel();
			const auto leave = m_asm.newLabel();

			m_asm.ldr(func, dspPtr(m_dsp.getInterruptFunc(), 8));
			m_asm.cmp(func, regPeriphFunc);
			m_asm.b(asmjit::arm::CondCode::kNE, somethingToDo);
			m_asm.ldr(arg0, Jitmem::makePtr(regPtrTargetClock, 8));
			m_asm.ldr(arg1, dspPtr(m_dsp.getInstructionCounter(), 8));
			m_asm.cmp(arg0, arg1);
			m_asm.b(asmjit::arm::CondCode::kLS, somethingToDo);

			m_asm.bind(next);
			m_asm.ldr(func, dspPtr(m_dsp.getJitEntries(), 8));
			m_asm.ldr(r32(arg1), dspPtr(m_dsp.regs().pc.var, 4));
			m_asm.ldr(func, Jitmem::makePtr(func, arg1, 3, 8));
			m_asm.mov(arg0, regDspPtr);
			m_asm.br(func);

			addColdCode([this, somethingToDo, next, leave, arg0, func, returnAddress]()
			{
				m_asm.bind(somethingToDo);
				m_asm.cbz(regPeriphFunc, leave);
				m_asm.subs(r32(regBlockCounter), r32(regBlockCounter), asmjit::Imm(1));
				m_asm.b(asmjit::arm::CondCode::kLE, leave);
				m_asm.push(returnAddress);
				m_asm.sub(arg0, regDspPtr, asmjit::Imm(reinterpret_cast<const uint8_t*>(&m_dsp.regs()) - reinterpret_cast<const uint8_t*>(&m_dsp)));
				m_asm.blr(func);
				m_asm.pop(returnAddress);
				m_asm.jmp(next);
				m_asm.bind(leave);
				m_asm.ret();
			});
			return;
		}
#endif
		m_asm.ret();
	}

	void JitBlock::jumpToOneOf(const JitCondCode _ccTrue, const JitBlockRuntimeData* _childTrue, const JitBlockRuntimeData* _childFalse) const
	{
#ifdef HAVE_ARM64
		if(m_directJumps)
		{
			jumpToChild(_childTrue, _ccTrue);
			jumpToChild(_childFalse);
			return;
		}
#endif
		auto regTrue = getJumpTarget(r64(g_funcArgGPs[1]), _childTrue);
		auto regFalse = getJumpTarget(r64(g_funcArgGPs[2]), _childFalse);

#ifdef HAVE_ARM64
		m_asm.csel(regFalse, regTrue, regFalse, _ccTrue);
		m_asm.br(regFalse);
#else
		m_asm.cmov(_ccTrue, regFalse, regTrue);
		m_asm.jmp(regFalse);
#endif
	}
}
