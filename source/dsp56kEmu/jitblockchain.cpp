#include "jitblockchain.h"

#include "dsp.h"
#include "jitasmjithelpers.h"
#include "jitblockruntimedata.h"
#include "jitblock.h"
#include "jitemitter.h"
#include "jitoptimizer.h"
#include "jitprofilingsupport.h"
#include "dsp56kBase/profiler.h"
#include "asmjit/core/jitruntime.h"
#include "jitblockemitter.h"

namespace dsp56k
{
	void funcRun(JitDspPtr* _jit, TWord _pc) noexcept;
	void funcCreate(JitDspPtr* _jit, TWord _pc) noexcept;
	void funcRecreate(JitDspPtr* _jit, TWord _pc) noexcept;

	JitBlockChain::JitBlockChain(Jit& _jit, const JitDspMode& _mode, const size_t _usedFuncSize) : m_jit(_jit), m_mode(_mode)
	{
		m_logger.reset(new AsmJitLogger());
		m_errorHandler.reset(new AsmJitErrorHandler());

		// Initialize MmuArrays with the full P memory size for lazy allocation
		const auto& mem = _jit.dsp().memory();
		const auto pSize = mem.sizeP();

#ifdef __APPLE__
		// the whole address range of the DSP: a program that runs outside of its memory ends in Jit::create, not in a crash
		m_jitFuncs.init(0x1000000, &funcCreate);
#else
		m_jitFuncs.init(pSize, &funcCreate);
#endif
		m_jitFuncs.setResizedCallback([this]() { onFuncsResized(); });

		m_jitCache.init(pSize, [](JitCacheEntry* _ptr, size_t _count)
		{
			for (size_t i = 0; i < _count; ++i)
				new (&_ptr[i]) JitCacheEntry();
		});

		if(_usedFuncSize)
			ensureFuncSize(_usedFuncSize);
	}

	JitBlockChain::~JitBlockChain()
	{
		// an entry holds a block or single op cache only where its MMU block was made private
		m_jitCache.forEachPrivate([this](const size_t _i)
		{
			auto& e = m_jitCache[_i];

			if(e.block)
				destroy(e.block);

			releaseSingleOpCache(static_cast<TWord>(_i));
		});

		m_jitCache.clear();
	}

	void JitBlockChain::releaseSingleOpCache(const TWord _pc)
	{
		if(_pc >= m_jitCache.size())
			return;

		auto& e = m_jitCache[_pc];

		if(!e.singleOpCache)
			return;

		for (const auto& it : *e.singleOpCache)
			release(it.second);

		delete e.singleOpCache;
		e.singleOpCache = nullptr;
	}

	void JitBlockChain::forgetLoopEnd(const TWord _loopEnd)
	{
		const TWord la = _loopEnd - 1;

		if(auto* block = getBlock(la))
		{
			// compiled with this loop end already, it ends there with the loop end code, see JitBlock::getInfo
			const auto& info = block->getInfo();
			const auto hasLoopEnd = block->getPCFirst() + block->getPMemSize() == _loopEnd &&
				(info.terminationReason == JitBlockInfo::TerminationReason::LoopEnd || info.hasFlag(JitBlockInfo::Flags::BranchAtLoopEnd));

			// code that is being generated links to it already, it goes when that is done, see create()
			if(!hasLoopEnd && isBeingGeneratedRecursive(block))
				m_loopEndsToForget.push_back(_loopEnd);
			else if(!hasLoopEnd)
				destroy(block);
		}

		// A destroyed single instruction block is kept for reuse by its opcode and would come back without the loop end. A two
		// word instruction starts a word earlier.
		releaseSingleOpCache(la);
		releaseSingleOpCache(la - 1);
	}

	bool JitBlockChain::canBeDefaultExecuted(TWord _pc) const
	{
		if(_pc >= m_jitCache.size())
			return false;

		const auto& e = m_jitCache[_pc];
		if (!e.block || Jit::checksModeChange(e.block->getInfo()))
			return false;
		return m_jitFuncs[_pc] == e.block->getFunc() || m_jitFuncs[_pc] == &funcRun;
	}

	void JitBlockChain::occupyArea(JitBlockRuntimeData* _block)
	{
		const auto first = _block->getPCFirst();
		const auto last = first + _block->getPMemSize();

		ensureSize(first, last - 1);

		for (auto i = first; i < last; ++i)
		{
			assert(m_jitCache[i].block == nullptr || m_jitCache[i].block == _block);
			if(!m_jitCache[i].block)
				m_jit.onAddressOccupied(i);
			m_jitCache[i].block = _block;
			if (i == first)
				m_jitFuncs[i] = Jit::updateRunFunc(m_jitCache[i]);
			else
				m_jitFuncs[i] = &funcRecreate;
		}

		m_jit.addLoop(_block->getInfo());
	}

	void JitBlockChain::unoccupyArea(const JitBlockRuntimeData* _block)
	{
		const auto first = _block->getPCFirst();
		const auto last = first + _block->getPMemSize();

		ensureSize(first, last - 1);

		for(auto i=first; i<last; ++i)
		{
			if(m_jitCache[i].block)
				m_jit.onAddressUnoccupied(i);
			m_jitCache[i].block = nullptr;
			m_jitFuncs[i] = &funcCreate;
		}

		const auto& info = _block->getInfo();
		m_jit.removeLoop(info);
	}

	void JitBlockChain::create(const TWord _pc, bool _execute)
	{
//		LOG("Create @ " << HEX(_pc));// << std::endl << cacheEntry.block->getDisasm());

		ensureCacheSize(_pc, _pc+1);

		if(!makeRoomForFirstInstruction(_pc))
		{
			// only a block that is being generated can be in the way, and no code runs while blocks are being generated
			assert(!_execute);
			return;
		}

		auto& cacheEntry = m_jitCache[_pc];

		if(cacheEntry.singleOpCache)
		{
			TWord opA;
			TWord opB;
			m_jit.dsp().memory().getOpcode(_pc, opA, opB);

			// try to find two-word op first
			auto key = JitBlockRuntimeData::getSingleOpCacheKey(opA, opB);

			auto it = cacheEntry.findSingleOp(key);

			uint32_t cacheEntryLen = 2;

			// if not found, try one-word op
			if(!cacheEntry.isValid(it))
			{
				key = JitBlockRuntimeData::getSingleOpCacheKey(opA, JitBlockRuntimeData::SingleOpCacheIgnoreWordB);
				it = cacheEntry.findSingleOp(key);
				cacheEntryLen = 1;
			}

			if(cacheEntry.isValid(it))
			{
				if(cacheEntryLen == 1 || m_jitCache[_pc+1].block == nullptr)
				{
//					LOG("Returning single-op " << HEX(opA) << " at PC " << HEX(_pc));
					assert(cacheEntry.block == nullptr);

					auto* block = it->second;
					cacheEntry.removeSingleOp(it);

					occupyArea(block);

					if(_execute)
						exec(_pc);
					return;
				}
			}
		}

		emit(_pc);

		if(m_generatingBlocks.empty() && !m_loopEndsToForget.empty())
		{
			std::vector<TWord> loopEnds;
			loopEnds.swap(m_loopEndsToForget);
			for (const auto loopEnd : loopEnds)
				forgetLoopEnd(loopEnd);
		}

		if(_execute)
			exec(_pc);
	}

	bool JitBlockChain::makeRoomForFirstInstruction(const TWord _pc)
	{
		/*	A block takes its first instruction whole, see JitBlock::getInfo, so a block that starts on a later word of it
			has to go - unless it, or a block that jumps to it, is being generated. Then no block can start at _pc for now.
		*/
		const auto pcEnd = _pc + JitBlock::getInstructionLength(m_jit.dsp(), _pc);

		for(auto pc = _pc + 1; pc < pcEnd; ++pc)
		{
			const auto block = getBlock(pc);

			if(!block)
				continue;

			if(isBeingGeneratedRecursive(block))
				return false;

			destroy(block);
		}
		return true;
	}

	void JitBlockChain::exec(const TWord _pc, const TJitFunc& _f) const
	{
		m_jit.getTrampoline().execOne(&m_jit.dsp().regs(), _pc, _f);
	}

	void JitBlockChain::destroyParents(JitBlockRuntimeData* _block)
	{
		for (const auto parent : _block->getParents())
		{
			if(parent >= m_jitCache.size())
				continue;

			const auto& e = m_jitCache[parent];

			if (e.block)
				destroy(e.block);

			// single op cached entries that are calling the child block need to go, too. They have been created at a time when _block was not a volatile P block yet
			if(e.singleOpCache)
			{
				for(auto it = e.singleOpCache->begin(); it != e.singleOpCache->end();)
				{
					auto* b = it->second;
					if (b->getChild() == _block->getPCFirst() || b->getNonBranchChild() == _block->getPCFirst())
					{
						release(b);
						e.singleOpCache->erase(it++);
					}
					else
					{
						++it;
					}
				}
			}
		}
		_block->clearParents();
	}

	void JitBlockChain::destroy(JitBlockRuntimeData* _block)
	{
		destroyParents(_block);

		unoccupyArea(_block);

		if(m_jit.getConfig().cacheSingleOpBlocks && _block->getPMemSize() <= 2 && _block->getEncodedInstructionCount() == 1)
		{
			// if a single-word-op, cache it
			const auto first = _block->getPCFirst();
			auto& cacheEntry = m_jitCache[first];
			const auto op = _block->getSingleOpCacheKey();

			if(!cacheEntry.containsSingleOp(op))
			{
//				LOG("Caching single-op block " << HEX(op) << " at PC " << HEX(first));

				cacheEntry.addSingleOp(op, _block);
				return;
			}
		}

//		LOG("Destroying JIT block at PC " << HEX(first) << ", length " << _block->getPMemSize() << ", asm = " << _block->getDisasm());

		release(_block);
	}

	void JitBlockChain::destroy(const TWord _pc)
	{
		if(_pc >= m_jitCache.size())
			return;

		const auto block = m_jitCache[_pc].block;
		if (block)
			destroy(block);
	}

	void JitBlockChain::destroyToRecreate(const TWord _pc)
	{
		if(_pc >= m_jitCache.size())
			return;

		const auto block = m_jitCache[_pc].block;

		if (block && block->getPCFirst() != _pc)
			destroy(block);
	}

	void JitBlockChain::release(JitBlockRuntimeData* _block)
	{
#if DSP56300_DEBUGGER
		auto* d = m_jit.dsp().getDebugger();
		if(d)
			d->onJitBlockDestroyed(m_mode, _block->getInfo().pc);
#endif
		assert(m_codeSize >= _block->codeSize());
		m_codeSize -= _block->codeSize();
		m_jit.getTrampoline().releaseCode(_block->getFunc());

		m_jit.releaseBlockRuntimeData(_block);

//		LOG("Total code size now " << (m_codeSize >> 10) << "kb");
	}

	void JitBlockChain::recreate(const TWord _pc)
	{
		// there is code, but the JIT block does not start at the PC position that we want to run. We need to throw the block away and regenerate
//		LOG("Unable to jump into the middle of a block, destroying existing block & recreating from " << HEX(pc));
		m_jit.destroyToRecreate(_pc);
		create(_pc, true);
	}

	JitBlockRuntimeData* JitBlockChain::getChildBlock(JitBlockRuntimeData* _parent, TWord _pc, bool _allowCreate/* = true*/)
	{
		if (!m_jit.getConfig().linkJitBlocks)
			return nullptr;

		if (_parent)
			occupyArea(_parent);

		if (m_jit.isVolatileP(_pc))
			return nullptr;

		if(_pc >= m_jit.dsp().memory().sizeP() || (!_allowCreate && _pc >= m_jitCache.size()))
			return nullptr;

		ensureSize(_pc, _pc);

		{
			const auto& e = m_jitCache[_pc];

			if (e.block && e.block->getPCFirst() == _pc)
			{
				// block is still being generated (circular reference)
				if (m_jitFuncs[_pc] == nullptr)
					return nullptr;

				if (!canBeDefaultExecuted(_pc))
					return nullptr;

				return e.block;
			}

			if (!_allowCreate)
				return nullptr;

			// If we jump into the middle of an existing block, this block needs to be regenerated.
			// However, we can only destroy blocks that are not part of the recursive generation that is running at the moment
			if (isBeingGeneratedRecursive(e.block))
				return nullptr;

			// regenerate otherwise
			if (e.block)
				destroy(e.block);
		}

		create(_pc, false);

		if (!canBeDefaultExecuted(_pc))
			return nullptr;

		// if the block covers any volatile P, do not return it as a child block. If this block is recreated because
		// it is overwritten, it will cause recreations of all parent blocks, we don't want that
		const auto& e = m_jitCache[_pc];
		for(TWord i=_pc; i<_pc + e.block->getPMemSize(); ++i)
		{
			if(m_jit.isVolatileP(i))
				return nullptr;
		}
		return e.block;
	}

	JitBlockRuntimeData* JitBlockChain::emit(TWord _pc)
	{
		/*	Without dynamicFastInterrupts, every block in the vector table is compiled as a fast interrupt: two words at most and
			no PC update, the interrupted program's PC is restored by the caller. Blocks are compiled on first execution and
			an interrupt sets the processing mode before its vector runs, so a vector block compiled in any other mode is
			ordinary code in the vector region, reached by a jump or call. It would never advance the PC and the DSP spins
			on it without any other symptom, so say so.
		*/
#ifndef NDEBUG
		if(m_jit.dsp().isVectorAddress(_pc) && !m_jit.getConfig().dynamicFastInterrupts && m_jit.dsp().getProcessingMode() != DSP::FastInterrupt)
		{
			LOG("Ordinary code runs in the interrupt vector region at " << HEX(_pc) << " but JitConfig::dynamicFastInterrupts is "
				"disabled. The JIT compiles it as fast interrupt code that does not advance the PC and the DSP will hang there. "
				"Enable dynamicFastInterrupts for this device.");
			assert(false && "ordinary code in the vector region with dynamicFastInterrupts disabled");
		}
#endif

		const ProfilerScope profilerScope("JitBlockChain::emit");

		auto* emitter = m_jit.acquireEmitter(_pc);

//		m_logger->addFlags(asmjit::FormatFlags::kHexImms | /*asmjit::FormatFlags::kHexOffsets |*/ asmjit::FormatFlags::kMachineCode);
//		emitter->codeHolder.setLogger(m_logger.get());

		auto initEmitter = [&]()
		{
			if(m_jit.getConfig().asmjitDiagnostics)
			{
				emitter->emitter.addDiagnosticOptions(asmjit::DiagnosticOptions::kValidateIntermediate);
				emitter->emitter.addDiagnosticOptions(asmjit::DiagnosticOptions::kValidateAssembler);
			}

			emitter->codeHolder.setErrorHandler(m_errorHandler.get());
			emitter->codeHolder.init(m_jit.getRuntime()->environment());
			emitter->codeHolder.attach(&emitter->emitter);
		};

		initEmitter();

		auto* b = m_jit.acquireBlockRuntimeData();

		m_errorHandler->setBlock(b);

		m_generatingBlocks.insert(std::make_pair(_pc, b));

		auto emitBlock = [&]()
		{
			return emitter->block.emit(*b, this, _pc, m_jitCache, m_jit.getVolatileP(), m_jit.getLoops(), m_jit.getLoopEnds(), m_jit.getProfilingSupport());
		};

		bool keepLoopRegs = true;
		bool directJumps = true;

		auto emitAgain = [&]()
		{
			emitter->reset(m_jit.getConfig(_pc));
			if(!keepLoopRegs)
				emitter->block.disableKeepingLoopRegs();
			if(!directJumps)
				emitter->block.disableDirectJumps();
			initEmitter();
			// looking for children has registered the block already, it would find itself in the way
			if(m_jitCache[_pc].block == b)
				unoccupyArea(b);
			b->reset();
			return emitBlock();
		};

		auto emitted = emitBlock();

		if(!emitted && emitter->block.keepsLoopRegs())
		{
			keepLoopRegs = false;
			emitted = emitAgain();
		}

		if(!emitted)
		{
			LOG("FATAL: code generation failed for PC " << HEX(_pc));
			m_jit.releaseBlockRuntimeData(b);
			m_generatingBlocks.erase(_pc);
			m_jit.releaseEmitter(emitter);
			return nullptr;
		}

		TJitFunc func;

		auto addCode = [&]()
		{
			if(m_jit.getConfig().enableOptimizer)
			{
				JitOptimizer optimizer(emitter->emitter);
				optimizer.optimize();
			}

			emitter->emitter.finalize();

			return m_jit.getRuntime()->add(&func, &emitter->codeHolder);
		};

		auto err = addCode();

		if(err && emitter->block.hasDirectJumps())
		{
			directJumps = false;
			if(emitAgain())
				err = addCode();
		}

		m_generatingBlocks.erase(_pc);

		if(err)
		{
			const auto* const errString = asmjit::DebugUtils::errorAsString(err);
			LOG("JIT failed: " << err << " - " << errString << "PC " << HEX(_pc));
			m_jit.releaseEmitter(emitter);
			return nullptr;
		}

		b->finalize(func, emitter->codeHolder);
		m_codeSize += emitter->codeHolder.codeSize();

		m_jit.releaseEmitter(emitter);

//		LOG("Total code size now " << (m_codeSize >> 10) << "kb");

		occupyArea(b);

		auto* profiling = m_jit.getProfilingSupport();
		if (profiling)
			profiling->addJitBlock(*b);

#if DSP56300_DEBUGGER
		auto* d = m_jit.dsp().getDebugger();
		if(d)
			d->onJitBlockCreated(m_mode, b);
#endif
		return b;
	}

	bool JitBlockChain::isBeingGeneratedRecursive(const JitBlockRuntimeData* _block) const
	{
		if (!_block)
			return false;

		if (isBeingGenerated(_block))
			return true;

		for (const auto parent : _block->getParents())
		{
			if(parent >= m_jitCache.size())
				continue;

			const auto& e = m_jitCache[parent];
			if (isBeingGeneratedRecursive(e.block))
				return true;
		}
		return false;
	}

	bool JitBlockChain::isBeingGenerated(const JitBlockRuntimeData* _block) const
	{
		if (_block == nullptr)
			return false;

		for (const auto& it : m_generatingBlocks)
		{
			if (it.second == _block)
				return true;
		}
		return false;
	}

	bool JitBlockChain::ensureSize(const size_t _first, const size_t _last)
	{
		const auto a = m_jitCache.ensureBlocksForRange(_first, _last);
		const auto b = m_jitFuncs.ensureBlocksForRange(_first, _last);
		return a || b;
	}

	void JitBlockChain::onFuncsResized() const
	{
		m_jit.onFuncsResized(*this);
	}

	bool JitBlockChain::ensureCacheSize(const size_t _first, const size_t _last)
	{
		return m_jitCache.ensureBlocksForRange(_first, _last);
	}

	bool JitBlockChain::ensureFuncSize(const size_t _address)
	{
		return m_jitFuncs.ensureBlockForIndex(_address);
	}
}
