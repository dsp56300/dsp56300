#include "jitoptimizer.h"

#include <algorithm>
#include <set>
#include <vector>

#if defined(_WIN32) && defined(_DEBUG)
#include "dsp56kBase/logging.h"
#endif

#include <asmjit/asmjit.h>

#include "jitemitter.h"

namespace dsp56k
{
	using InstId = asmjit::InstId;

#ifdef HAVE_ARM64
	using Inst = asmjit::a64::Inst;
#else
	namespace Inst = asmjit::x86::Inst;
#endif

	// asmjit reports the second register of a paired load as read only
	static bool isSecondLoadedReg([[maybe_unused]] const asmjit::InstNode* _inst, [[maybe_unused]] const uint32_t _op)
	{
#ifdef HAVE_ARM64
		return _op == 1 && _inst->id() == Inst::kIdLdp;
#else
		return false;
#endif
	}

	JitOptimizer::JitOptimizer(JitEmitter& _emitter) : m_asm(_emitter)
	{
	}

	uint32_t JitOptimizer::regIndex(uint32_t _group, uint32_t _id)
	{
		if(_group == static_cast<uint32_t>(asmjit::RegGroup::kGp))
			return kGpBase + (_id < 32 ? _id : 31);
		if(_group == static_cast<uint32_t>(asmjit::RegGroup::kVec))
			return kVecBase + (_id < 32 ? _id : 31);
		return kFlagsIdx;
	}

	uint32_t JitOptimizer::regIndex(const asmjit::Operand& _op, bool& _valid)
	{
		if(!_op.isReg())
		{
			_valid = false;
			return 0;
		}
		const auto& reg = _op.as<asmjit::BaseReg>();
		if(!reg.isPhysReg() || (!reg.isGp() && !reg.isVec()))
		{
			_valid = false;
			return 0;
		}
		_valid = true;
		return regIndex(static_cast<uint32_t>(reg.group()), reg.id());
	}

	size_t JitOptimizer::optimize()
	{
		size_t total = 0;

		// Run constant folding then dead code elimination in a loop.
		// Constant folding creates dead code (e.g. mov reg,reg replaced with
		// mov reg,imm makes the source's mov dead).  DCE may expose further
		// folding opportunities.  Iterate until stable.
		for(bool first = true;; first = false)
		{
			const size_t folded = constantFolding() + spillCopyPropagation();

			// without new changes, looking for dead code a second time does not find any
			if(!folded && !first)
				break;

			const size_t changed = folded + deadCodeElimination();
			total += changed;
			if(changed == 0)
				break;
		}

#if defined(_WIN32) && defined(_DEBUG)
		if(total > 0)
			LOG("JitOptimizer: " << total << " optimizations applied");
#endif

		return total;
	}

	int64_t JitOptimizer::maskToRegSize(const asmjit::Operand& _reg, int64_t _value)
	{
		if(!_reg.isReg())
			return _value;
		const auto size = _reg.as<asmjit::BaseReg>().size();
		if(size <= 4)
			return static_cast<int64_t>(static_cast<uint32_t>(_value));
		return _value;
	}

	bool JitOptimizer::areFlagsLive(const asmjit::BaseNode* _node) const
	{
		const auto arch = asmjit::Environment::host().arch();

		for(auto* n = _node->next(); n; n = n->next())
		{
			// Labels don't modify flags — skip them.
			// Only actual control flow (branches, calls) is a boundary.
			if(n->isLabel())
				continue;

			if(isControlFlow(n))
				return true;

			if(!n->isInst())
				continue;

			const auto* inst = n->as<asmjit::InstNode>();
			asmjit::InstRWInfo rw{};
			if(asmjit::InstAPI::queryRWInfo(arch, inst->baseInst(), inst->operands(), inst->opCount(), &rw) != asmjit::kErrorOk)
				return true;

			if(readsFlags(inst, rw))
				return true;

			if(writesFlags(inst, rw))
				return false;
		}

		return true;
	}

	bool JitOptimizer::hasBackwardJump() const
	{
		std::vector<uint32_t> labels;

		for(auto* node = m_asm.firstNode(); node; node = node->next())
		{
			if(node->isLabel())
			{
				labels.push_back(node->as<asmjit::LabelNode>()->labelId());
			}
			else if(node->isInst() && !labels.empty())
			{
				const auto* inst = node->as<asmjit::InstNode>();
				for(uint32_t i = 0; i < inst->opCount(); ++i)
				{
					if(inst->op(i).isLabel() && std::find(labels.begin(), labels.end(), inst->op(i).id()) != labels.end())
						return true;
				}
			}
		}
		return false;
	}

	// Dead code elimination using backward liveness analysis.
	// An instruction is dead if it only writes to registers (and/or flags) that are
	// not in the live set, and has no other side effects.
	size_t JitOptimizer::deadCodeElimination() const
	{
		// what is live at a jump is what is live at its target. Going backward, the target of a jump back, as at the end
		// of a loop or of cold code, has not been seen yet: repeat until nothing is added anymore
		LabelLiveness labels;

		if(hasBackwardJump())
		{
			while(eliminateDeadCode(labels, false)) {}
		}

		return eliminateDeadCode(labels, true);
	}

	// what the caller of a block, the next block or the function that is jumped to instead relies on
	JitOptimizer::RegBits JitOptimizer::getLiveAtExit()
	{
		RegBits live;
#ifdef HAVE_ARM64
		live.set(kGpBase + 0);	// the arguments of a TJitFunc
		live.set(kGpBase + 1);

		for(const auto& gp : g_nonVolatileGPs)
			live.set(kGpBase + gp.id());
		for(const auto& gp : g_trampolineSavedGPs)
			live.clr(kGpBase + gp.id());

		live.set(kGpBase + 30);	// return address
		live.set(kGpBase + 31);	// stack

		for(const auto& xmm : g_nonVolatileXMMs)
			live.set(kVecBase + xmm.id());
#else
		for(uint32_t i = 0; i < kRegCount; ++i)
			live.set(i);
#endif
		return live;
	}

	// For instructions of which each bit of the result depends on certain bits of the sources: reports that nobody looks at
	// the bits that the instruction changes, or replaces the live bits of the result by those of the sources
	JitOptimizer::BitLiveness JitOptimizer::updateLiveBits(RegBits& _live, const asmjit::InstNode* _inst)
	{
#ifdef HAVE_ARM64
		switch(_inst->id())
		{
		case Inst::kIdBfi:	case Inst::kIdBfxil:
		case Inst::kIdUbfx:	case Inst::kIdSbfx:
		case Inst::kIdUbfiz:	case Inst::kIdSbfiz:
		case Inst::kIdLsl:	case Inst::kIdLsr:
		case Inst::kIdAnd:	case Inst::kIdOrr:	case Inst::kIdEor:
		case Inst::kIdMov:
			break;
		default:
			return BitLiveness::Unknown;
		}

		const auto count = _inst->opCount();

		if(count < 2 || !_inst->op(0).isReg() || !_inst->op(0).as<asmjit::BaseReg>().isGp())
			return BitLiveness::Unknown;

		uint32_t regs[3] = {};
		uint64_t imms[4] = {};
		uint32_t regCount = 0;
		uint32_t immCount = 0;

		for(uint32_t i = 0; i < count; ++i)
		{
			bool valid;
			const auto idx = regIndex(_inst->op(i), valid);

			if(valid && idx < kVecBase && regCount < 3 && !immCount && _inst->op(i).as<asmjit::BaseReg>().id() < 31)
			{
				regs[regCount++] = idx;
			}
			else if(_inst->op(i).isImm() && immCount < 4)
			{
				// other than a shift to the left of the last source, which looks like a number
				if(_inst->op(i).as<asmjit::Imm>().predicate())
					return BitLiveness::Unknown;
				imms[immCount++] = _inst->op(i).as<asmjit::Imm>().valueAs<uint64_t>();
			}
			else
				return BitLiveness::Unknown;
		}

		const auto dst = regs[0];
		const auto src = regs[1];

		// An instruction for 32 bits clears the upper ones. It has an effect if someone looks at them
		const auto is32 = _inst->op(0).as<asmjit::BaseReg>().size() == 4;
		const auto regMask = is32 ? 0xffffffffull : ~0ull;
		const auto live = _live.gp[dst] & regMask;
		const auto upperLive = (_live.gp[dst] & ~regMask) != 0;

		if(!_live.gp[dst])
			return BitLiveness::Dead;

		auto lowBits = [](const uint64_t _count)
		{
			return _count >= 64 ? ~0ull : (1ull << _count) - 1;
		};

		auto update = [&](const uint64_t _dstLive, const uint64_t _srcLive)
		{
			_live.gp[dst] = _dstLive & regMask;
			_live.gp[src] |= _srcLive & regMask;
			return BitLiveness::Updated;
		};

		switch(_inst->id())
		{
		case Inst::kIdBfi:
		case Inst::kIdBfxil:
			{
				if(regCount != 2 || immCount != 2)
					break;
				const auto isBfi = _inst->id() == Inst::kIdBfi;
				const auto field = isBfi ? lowBits(imms[1]) << imms[0] : lowBits(imms[1]);
				if(!(live & field) && !upperLive)
					return BitLiveness::Dead;
				return update(live & ~field, isBfi ? (live & field) >> imms[0] : (live & field) << imms[0]);
			}
		case Inst::kIdUbfx:
		case Inst::kIdSbfx:
			{
				if(regCount != 2 || immCount != 2)
					break;
				auto srcLive = (live & lowBits(imms[1])) << imms[0];
				if(_inst->id() == Inst::kIdSbfx && (live & ~lowBits(imms[1])))
					srcLive |= 1ull << (imms[0] + imms[1] - 1);
				return update(0, srcLive);
			}
		case Inst::kIdUbfiz:
		case Inst::kIdSbfiz:
			{
				if(regCount != 2 || immCount != 2)
					break;
				auto srcLive = (live >> imms[0]) & lowBits(imms[1]);
				if(_inst->id() == Inst::kIdSbfiz && (live & ~lowBits(imms[0] + imms[1])))
					srcLive |= 1ull << (imms[1] - 1);
				return update(0, srcLive);
			}
		case Inst::kIdLsl:
		case Inst::kIdLsr:
			if(regCount != 2 || immCount != 1 || imms[0] >= (is32 ? 32u : 64u))
				break;
			return update(0, _inst->id() == Inst::kIdLsl ? live >> imms[0] : live << imms[0]);
		case Inst::kIdMov:
			if(regCount != 2 || immCount)
				break;
			if(dst == src && !upperLive)
				return BitLiveness::Dead;
			return update(0, live);
		case Inst::kIdAnd:
		case Inst::kIdOrr:
		case Inst::kIdEor:
			if(regCount == 2 && immCount == 1)
			{
				const auto isAnd = _inst->id() == Inst::kIdAnd;
				const auto changed = (isAnd ? ~imms[0] : imms[0]) & live;
				if(dst == src && !changed && !upperLive)
					return BitLiveness::Dead;
				return update(0, _inst->id() == Inst::kIdEor ? live : live & ~changed);
			}
			// the last source may be shifted to the left
			if(regCount == 3 && imms[0] < 64)
			{
				update(0, live);
				_live.gp[regs[2]] |= live >> imms[0];
				return BitLiveness::Updated;
			}
			break;
		default:
			break;
		}
#endif
		return BitLiveness::Unknown;
	}

	// Removes dead code or, if _remove is false, only adds to the registers that are live at labels. Returns the number of
	// instructions that were removed or of labels that changed
	size_t JitOptimizer::eliminateDeadCode(LabelLiveness& _labels, const bool _remove) const
	{
		const auto arch = asmjit::Environment::host().arch();
		size_t changes = 0;

		// Track live registers as a bitset — zero heap allocations.
		RegBits liveRegs;

		auto setAllLive = [&]()
		{
			liveRegs.clear();
			// Mark all GP and vector registers as live (conservative).
#ifdef HAVE_ARM64
			constexpr uint32_t gpCount = 32;  // x0-x30 + sp/xzr
#else
			constexpr uint32_t gpCount = 16;
#endif
			for(uint32_t id = 0; id < gpCount; ++id)
				liveRegs.set(kGpBase + id);
			for(uint32_t id = 0; id < 32; ++id)
				liveRegs.set(kVecBase + id);
			liveRegs.set(kFlagsIdx);
		};

		setAllLive();  // conservative at end of function

		// Walk the node list backward directly — no vector copy needed
		for(auto* node = m_asm.lastNode(); node; node = node->prev())
		{
			if(node->isLabel())
			{
				auto& live = _labels[node->as<asmjit::LabelNode>()->labelId()];
				if(live.add(liveRegs) && !_remove)
					++changes;
				continue;
			}

			if(!node->isInst())
				continue;

			auto* inst = node->as<asmjit::InstNode>();

			if(isControlFlow(node))
			{
				const asmjit::Operand* target = nullptr;

				for(uint32_t i = 0; i < inst->opCount(); ++i)
				{
					if(inst->op(i).isLabel())
						target = &inst->op(i);
				}

				if(target)
				{
					if(!isConditionalJump(inst))
						liveRegs.clear();
					liveRegs.add(_labels[target->id()]);
					liveRegs.set(kFlagsIdx);

					for(uint32_t i = 0; i < inst->opCount(); ++i)
					{
						bool valid;
						const auto idx = regIndex(inst->op(i), valid);
						if(valid)
							liveRegs.set(idx);
					}
				}
				else if(isExit(inst))
				{
					liveRegs = getLiveAtExit();

					for(uint32_t i = 0; i < inst->opCount(); ++i)
					{
						bool valid;
						const auto idx = regIndex(inst->op(i), valid);
						if(valid)
							liveRegs.set(idx);
					}
				}
				else
				{
					setAllLive();
				}
				continue;
			}

			asmjit::InstRWInfo rwInfo{};
			const auto err = asmjit::InstAPI::queryRWInfo(arch, inst->baseInst(), inst->operands(), inst->opCount(), &rwInfo);
			if(err != asmjit::kErrorOk)
				continue;

			if(!isSideEffectFree(inst, rwInfo))
			{
				// This instruction has side effects; conservatively mark all
				// register operands as live.
				for(uint32_t i = 0; i < inst->opCount(); ++i)
				{
					bool valid;
					const auto idx = regIndex(inst->op(i), valid);
					if(valid)
						liveRegs.set(idx);

					if(inst->op(i).isMem())
					{
						const auto& mem = inst->op(i).as<asmjit::BaseMem>();
						if(mem.hasBaseReg())
							liveRegs.set(regIndex(static_cast<uint32_t>(asmjit::RegGroup::kGp), mem.baseId()));
						if(mem.hasIndexReg())
							liveRegs.set(regIndex(static_cast<uint32_t>(asmjit::RegGroup::kGp), mem.indexId()));
					}
				}

				if(readsFlags(inst, rwInfo))
					liveRegs.set(kFlagsIdx);

				continue;
			}

			const auto bitLiveness = updateLiveBits(liveRegs, inst);

			if(bitLiveness == BitLiveness::Dead)
			{
				if(_remove)
				{
					m_asm.removeNode(node);
					++changes;
				}
				continue;
			}

			if(bitLiveness == BitLiveness::Updated)
				continue;

			// Side-effect-free instruction: check if all written outputs are dead.
			// Use a fixed stack array instead of std::vector (max 6 operands).
			bool anyWrittenLive = false;
			uint32_t writtenIndices[6];
			uint32_t writtenCount = 0;

			for(uint32_t i = 0; i < inst->opCount(); ++i)
			{
				bool valid;
				const auto idx = regIndex(inst->op(i), valid);
				if(!valid)
					continue;

				bool isWrite = false;
				if(i < rwInfo.opCount())
				{
					const auto& opInfo = rwInfo.operand(i);
					isWrite = opInfo.isWrite() || opInfo.isReadWrite();
				}

				if(isWrite)
				{
					writtenIndices[writtenCount++] = idx;
					if(liveRegs.test(idx))
						anyWrittenLive = true;
				}
			}

			if(writesFlags(inst, rwInfo))
			{
				if(liveRegs.test(kFlagsIdx))
					anyWrittenLive = true;
			}

			if(!anyWrittenLive && writtenCount > 0)
			{
				if(_remove)
				{
					m_asm.removeNode(node);
					++changes;
				}
				continue;
			}

			// Instruction is not dead. Update liveness.
			for(uint32_t i = 0; i < inst->opCount(); ++i)
			{
				bool valid;
				const auto idx = regIndex(inst->op(i), valid);
				if(valid)
				{
					if(i < rwInfo.opCount())
					{
						const auto& opInfo = rwInfo.operand(i);
						if(opInfo.isWriteOnly())
							liveRegs.clr(idx);
						if(opInfo.isRead() || opInfo.isReadWrite())
							liveRegs.set(idx);
					}
					else
					{
						liveRegs.set(idx);
					}
				}

				if(inst->op(i).isMem())
				{
					const auto& mem = inst->op(i).as<asmjit::BaseMem>();
					if(mem.hasBaseReg())
						liveRegs.set(regIndex(static_cast<uint32_t>(asmjit::RegGroup::kGp), mem.baseId()));
					if(mem.hasIndexReg())
						liveRegs.set(regIndex(static_cast<uint32_t>(asmjit::RegGroup::kGp), mem.indexId()));
				}
			}

			if(writesFlags(inst, rwInfo))
				liveRegs.clr(kFlagsIdx);
			if(readsFlags(inst, rwInfo))
				liveRegs.set(kFlagsIdx);

		}

		return changes;
	}

	// Constant folding: track known constant values in registers and evaluate
	// arithmetic at compile time when all inputs are constants.
	size_t JitOptimizer::constantFolding()
	{
		const auto arch = asmjit::Environment::host().arch();
		size_t folded = 0;

		ConstMap constants;
		LabelConstMap labelConstants;

		// a label that is jumped back to is reached with other values than those in front of it
		std::set<uint32_t> seenLabels, loopLabels;
		for(auto* node = m_asm.firstNode(); node; node = node->next())
		{
			if(node->isLabel())
				seenLabels.insert(node->as<asmjit::LabelNode>()->labelId());
			else if(node->isInst() && isControlFlow(node))
			{
				const auto* inst = node->as<asmjit::InstNode>();
				for(uint32_t i = 0; i < inst->opCount(); ++i)
				{
					if(inst->op(i).isLabel() && seenLabels.count(inst->op(i).id()))
						loopLabels.insert(inst->op(i).id());
				}
			}
		}

		for(auto* node = m_asm.firstNode(); node;)
		{
			auto* next = node->next();

			// At control flow, save the pre-branch constants so they can be
			// intersected at the target label.  This allows folding through
			// if/else constructs where the constant is set before the branch.
			if(isControlFlow(node))
			{
				bool isConditional = false;

				if(node->isInst())
				{
					const auto* cfInst = node->as<asmjit::InstNode>();
					for(uint32_t i = 0; i < cfInst->opCount(); ++i)
					{
						if(cfInst->op(i).isLabel())
						{
							isConditional = true;
							const auto labelId = cfInst->op(i).as<asmjit::Label>().id();
							auto* existing = labelConstants.find(labelId);
							if(!existing)
							{
								auto& m = labelConstants.insert(labelId);
								m = constants;
							}
							else
							{
								existing->intersect(constants);
							}
						}
					}
				}

				// Conditional branches: fall-through keeps all constants.
				// Unconditional jumps/calls/ret: clear all (code after is dead or unknown).
				if(!isConditional)
					constants.clear();

				node = next;
				continue;
			}

			if(node->isLabel())
			{
				// At labels: intersect current (fall-through) constants with
				// the saved branch-path constants.
				const auto labelId = node->as<asmjit::LabelNode>()->labelId();
				auto* saved = labelConstants.find(labelId);
				if(saved)
				{
					constants.intersect(*saved);
					labelConstants.erase(labelId);
				}
				else
				{
					// No branch targets this label — it's only reached via
					// fall-through.  Preserve current constants.
				}

				if(loopLabels.count(labelId))
					constants.clear();

				node = next;
				continue;
			}

			if(!node->isInst())
			{
				node = next;
				continue;
			}

			auto* inst = node->as<asmjit::InstNode>();
			const auto instId = inst->id();
			const auto opCount = inst->opCount();

			asmjit::InstRWInfo rwInfo{};
			const auto err = asmjit::InstAPI::queryRWInfo(arch, inst->baseInst(), inst->operands(), opCount, &rwInfo);
			if(err != asmjit::kErrorOk)
			{
				node = next;
				continue;
			}

			const bool flagsAreLive = writesFlags(inst, rwInfo) && areFlagsLive(node);

			bool didFold = false;

			// Pattern: mov reg, imm -> track constant
#ifdef HAVE_ARM64
			if(instId == Inst::kIdMov || instId == Inst::kIdMovz || instId == Inst::kIdMovn)
#else
			if(instId == Inst::kIdMov)
#endif
			{
				if(opCount == 2 && inst->op(0).isReg() && inst->op(1).isImm())
				{
					bool valid;
					const auto idx = regIndex(inst->op(0), valid);
					if(valid)
						constants.set(idx, maskToRegSize(inst->op(0), inst->op(1).as<asmjit::Imm>().value()));
					node = next;
					continue;
				}

				// mov reg, reg -> propagate constant, replace with mov reg, imm if known
				if(opCount == 2 && inst->op(0).isReg() && inst->op(1).isReg())
				{
					bool dstValid, srcValid;
					const auto dstIdx = regIndex(inst->op(0), dstValid);
					const auto srcIdx = regIndex(inst->op(1), srcValid);
					if(dstValid && srcValid)
					{
						if(constants.has(srcIdx))
						{
							const auto value = maskToRegSize(inst->op(0), constants.get(srcIdx));
							constants.set(dstIdx, value);
							inst->setOp(1, asmjit::Imm(value));
							++folded;
						}
						else
							constants.erase(dstIdx);
					}
					node = next;
					continue;
				}
			}

			// Binary operations: op dst, imm  (where dst is also a source, i.e. read-write)
			// If dst holds a known constant, fold the operation
#ifdef HAVE_ARM64
			if(instId == Inst::kIdAdd || instId == Inst::kIdSub ||
			   instId == Inst::kIdAnd || instId == Inst::kIdOrr || instId == Inst::kIdEor ||
			   instId == Inst::kIdLsl || instId == Inst::kIdLsr || instId == Inst::kIdAsr)
#else
			if(instId == Inst::kIdAdd || instId == Inst::kIdSub ||
			   instId == Inst::kIdAnd || instId == Inst::kIdOr || instId == Inst::kIdXor ||
			   instId == Inst::kIdShl || instId == Inst::kIdShr || instId == Inst::kIdSar ||
			   instId == Inst::kIdRol || instId == Inst::kIdRor || instId == Inst::kIdRorx)
#endif
			{
				if(opCount == 2 && inst->op(0).isReg() && inst->op(1).isImm())
				{
					bool valid;
					const auto dstIdx = regIndex(inst->op(0), valid);
					if(valid && constants.has(dstIdx))
					{
						{
							const auto regVal = constants.get(dstIdx);
							const auto immVal = inst->op(1).as<asmjit::Imm>().value();
							int64_t result = 0;
							bool canFold = true;

#ifdef HAVE_ARM64
							if     (instId == Inst::kIdAdd) result = regVal + immVal;
							else if(instId == Inst::kIdSub) result = regVal - immVal;
							else if(instId == Inst::kIdAnd) result = regVal & immVal;
							else if(instId == Inst::kIdOrr) result = regVal | immVal;
							else if(instId == Inst::kIdEor) result = regVal ^ immVal;
							else if(instId == Inst::kIdLsl) result = regVal << (immVal & 63);
							else if(instId == Inst::kIdLsr) result = static_cast<int64_t>(static_cast<uint64_t>(regVal) >> (immVal & 63));
							else if(instId == Inst::kIdAsr) result = regVal >> (immVal & 63);
							else canFold = false;
#else
							if     (instId == Inst::kIdAdd) result = regVal + immVal;
							else if(instId == Inst::kIdSub) result = regVal - immVal;
							else if(instId == Inst::kIdAnd) result = regVal & immVal;
							else if(instId == Inst::kIdOr)  result = regVal | immVal;
							else if(instId == Inst::kIdXor) result = regVal ^ immVal;
							else if(instId == Inst::kIdShl) result = regVal << (immVal & 63);
							else if(instId == Inst::kIdShr) result = static_cast<int64_t>(static_cast<uint64_t>(regVal) >> (immVal & 63));
							else if(instId == Inst::kIdSar) result = regVal >> (immVal & 63);
							else if(instId == Inst::kIdRol) result = static_cast<int64_t>((static_cast<uint64_t>(regVal) << (immVal & 63)) | (static_cast<uint64_t>(regVal) >> (64 - (immVal & 63))));
							else if(instId == Inst::kIdRor) result = static_cast<int64_t>((static_cast<uint64_t>(regVal) >> (immVal & 63)) | (static_cast<uint64_t>(regVal) << (64 - (immVal & 63))));
							else canFold = false;
#endif
							if(canFold && !flagsAreLive)
							{
								// Replace with: mov dst, result
								inst->setId(Inst::kIdMov);
								inst->setOpCount(2);
								inst->setOp(1, asmjit::Imm(result));
								constants.set(dstIdx, maskToRegSize(inst->op(0), result));
								didFold = true;
								++folded;
							}
						}
					}
				}

				// Binary operation: op dst, reg where both dst and reg are known constants
				// This handles patterns like:  add dst, src  where both hold known values
				if(!didFold && opCount == 2 && inst->op(0).isReg() && inst->op(1).isReg())
				{
					bool dstValid, srcValid;
					const auto dstIdx = regIndex(inst->op(0), dstValid);
					const auto srcIdx = regIndex(inst->op(1), srcValid);
					if(dstValid && srcValid && constants.has(dstIdx) && constants.has(srcIdx))
					{
						{
							const auto dstVal = constants.get(dstIdx);
							const auto srcVal = constants.get(srcIdx);
							int64_t result = 0;
							bool canFold = true;

#ifdef HAVE_ARM64
							if     (instId == Inst::kIdAdd) result = dstVal + srcVal;
							else if(instId == Inst::kIdSub) result = dstVal - srcVal;
							else if(instId == Inst::kIdAnd) result = dstVal & srcVal;
							else if(instId == Inst::kIdOrr) result = dstVal | srcVal;
							else if(instId == Inst::kIdEor) result = dstVal ^ srcVal;
							else canFold = false;
#else
							if     (instId == Inst::kIdAdd) result = dstVal + srcVal;
							else if(instId == Inst::kIdSub) result = dstVal - srcVal;
							else if(instId == Inst::kIdAnd) result = dstVal & srcVal;
							else if(instId == Inst::kIdOr)  result = dstVal | srcVal;
							else if(instId == Inst::kIdXor) result = dstVal ^ srcVal;
							else canFold = false;
#endif
							if(canFold && !flagsAreLive)
							{
								inst->setId(Inst::kIdMov);
								inst->setOpCount(2);
								inst->setOp(1, asmjit::Imm(result));
								constants.set(dstIdx, maskToRegSize(inst->op(0), result));
								didFold = true;
								++folded;
							}
						}
					}
				}

#ifndef HAVE_ARM64
				// x86 three-operand form: op dst, src, imm (e.g. imul)
				if(!didFold && opCount == 3 && inst->op(0).isReg() && inst->op(1).isReg() && inst->op(2).isImm())
				{
					bool srcValid;
					const auto srcIdx = regIndex(inst->op(1), srcValid);
					if(srcValid && constants.has(srcIdx))
					{
						{
							const auto srcVal = constants.get(srcIdx);
							const auto immVal = inst->op(2).as<asmjit::Imm>().value();
							int64_t result = 0;
							bool canFold = true;

							// Three-operand forms on x86 are less common for basic arithmetic
							// but handle the pattern if encountered
							if     (instId == Inst::kIdAdd) result = srcVal + immVal;
							else if(instId == Inst::kIdSub) result = srcVal - immVal;
							else if(instId == Inst::kIdAnd) result = srcVal & immVal;
							else if(instId == Inst::kIdOr)  result = srcVal | immVal;
							else if(instId == Inst::kIdXor) result = srcVal ^ immVal;
							else if(instId == Inst::kIdShl) result = srcVal << (immVal & 63);
							else if(instId == Inst::kIdShr) result = static_cast<int64_t>(static_cast<uint64_t>(srcVal) >> (immVal & 63));
							else if(instId == Inst::kIdSar) result = srcVal >> (immVal & 63);
							else if(instId == Inst::kIdRorx) result = static_cast<int64_t>((static_cast<uint64_t>(srcVal) >> (immVal & 63)) | (static_cast<uint64_t>(srcVal) << (64 - (immVal & 63))));
							else canFold = false;

							if(canFold && !flagsAreLive)
							{
								bool dstValid;
								const auto dstIdx2 = regIndex(inst->op(0), dstValid);
								if(dstValid)
								{
									inst->setId(Inst::kIdMov);
									inst->setOpCount(2);
									inst->setOp(0, inst->op(0));
									inst->setOp(1, asmjit::Imm(result));
									inst->resetOp(2);
									constants.set(dstIdx2, maskToRegSize(inst->op(0), result));
									didFold = true;
									++folded;
								}
							}
						}
					}
				}
#endif
			}

#ifndef HAVE_ARM64
			// x86: xor reg, reg -> constant 0
			if(instId == Inst::kIdXor && opCount == 2 && inst->op(0).isReg() && inst->op(1).isReg())
			{
				bool v0, v1;
				const auto i0 = regIndex(inst->op(0), v0);
				const auto i1 = regIndex(inst->op(1), v1);
				if(v0 && v1 && i0 == i1)
				{
					constants.set(i0, 0);
					node = next;
					continue;
				}
			}

			// x86: neg reg -> negate constant
			if(!flagsAreLive && instId == Inst::kIdNeg && opCount == 1 && inst->op(0).isReg())
			{
				bool valid;
				const auto idx = regIndex(inst->op(0), valid);
				if(valid && constants.has(idx))
				{
					const auto result = -constants.get(idx);
					inst->setId(Inst::kIdMov);
					inst->setOpCount(2);
					inst->setOp(1, asmjit::Imm(result));
					constants.set(idx, maskToRegSize(inst->op(0), result));
					++folded;
					didFold = true;
				}
			}

			// x86: not reg -> bitwise not constant
			if(!flagsAreLive && instId == Inst::kIdNot && opCount == 1 && inst->op(0).isReg())
			{
				bool valid;
				const auto idx = regIndex(inst->op(0), valid);
				if(valid && constants.has(idx))
				{
					const auto result = ~constants.get(idx);
					inst->setId(Inst::kIdMov);
					inst->setOpCount(2);
					inst->setOp(1, asmjit::Imm(result));
					constants.set(idx, maskToRegSize(inst->op(0), result));
					++folded;
					didFold = true;
				}
			}
#else
			// ARM64: neg reg, reg -> negate constant
			if(instId == Inst::kIdNeg && opCount == 2 && inst->op(0).isReg() && inst->op(1).isReg())
			{
				bool srcValid, dstValid;
				const auto srcIdx = regIndex(inst->op(1), srcValid);
				const auto dstIdx = regIndex(inst->op(0), dstValid);
				if(srcValid && constants.has(srcIdx) && dstValid)
				{
					const auto result = -constants.get(srcIdx);
					inst->setId(Inst::kIdMov);
					inst->setOp(1, asmjit::Imm(result));
					constants.set(dstIdx, maskToRegSize(inst->op(0), result));
					++folded;
					didFold = true;
				}
			}

			// ARM64: mvn reg, reg -> bitwise not constant
			if(instId == Inst::kIdMvn && opCount == 2 && inst->op(0).isReg() && inst->op(1).isReg())
			{
				bool srcValid, dstValid;
				const auto srcIdx = regIndex(inst->op(1), srcValid);
				const auto dstIdx = regIndex(inst->op(0), dstValid);
				if(srcValid && constants.has(srcIdx) && dstValid)
				{
					const auto result = ~constants.get(srcIdx);
					inst->setId(Inst::kIdMov);
					inst->setOp(1, asmjit::Imm(result));
					constants.set(dstIdx, maskToRegSize(inst->op(0), result));
					++folded;
					didFold = true;
				}
			}

			// ARM64 three-operand forms: op dst, src1, src2/imm
			if(!didFold &&
			   (instId == Inst::kIdAdd || instId == Inst::kIdSub ||
			    instId == Inst::kIdAnd || instId == Inst::kIdOrr || instId == Inst::kIdEor ||
			    instId == Inst::kIdLsl || instId == Inst::kIdLsr || instId == Inst::kIdAsr))
			{
				if(opCount == 3 && inst->op(0).isReg() && inst->op(1).isReg())
				{
					bool src1Valid;
					const auto src1Idx = regIndex(inst->op(1), src1Valid);
					if(src1Valid && constants.has(src1Idx))
					{
						const auto src1Val = constants.get(src1Idx);
						int64_t src2Val = 0;
						bool src2Known = false;

						if(inst->op(2).isImm())
						{
							src2Val = inst->op(2).as<asmjit::Imm>().value();
							src2Known = true;
						}
						else if(inst->op(2).isReg())
						{
							bool src2Valid;
							const auto src2Idx = regIndex(inst->op(2), src2Valid);
							if(src2Valid && constants.has(src2Idx))
							{
								src2Val = constants.get(src2Idx);
								src2Known = true;
							}
						}

						if(src2Known)
						{
							int64_t result = 0;
							bool canFold = true;

							if     (instId == Inst::kIdAdd) result = src1Val + src2Val;
							else if(instId == Inst::kIdSub) result = src1Val - src2Val;
							else if(instId == Inst::kIdAnd) result = src1Val & src2Val;
							else if(instId == Inst::kIdOrr) result = src1Val | src2Val;
							else if(instId == Inst::kIdEor) result = src1Val ^ src2Val;
							else if(instId == Inst::kIdLsl) result = src1Val << (src2Val & 63);
							else if(instId == Inst::kIdLsr) result = static_cast<int64_t>(static_cast<uint64_t>(src1Val) >> (src2Val & 63));
							else if(instId == Inst::kIdAsr) result = src1Val >> (src2Val & 63);
							else canFold = false;

							if(canFold && !flagsAreLive)
							{
								bool dstValid;
								const auto dstIdx = regIndex(inst->op(0), dstValid);
								if(dstValid)
								{
									inst->setId(Inst::kIdMov);
									inst->setOpCount(2);
									inst->setOp(1, asmjit::Imm(result));
									inst->resetOp(2);
									constants.set(dstIdx, maskToRegSize(inst->op(0), result));
									++folded;
									didFold = true;
								}
							}
						}
					}
				}
			}
#endif

			// If we didn't fold, update constant tracking based on what the instruction writes
			if(!didFold)
			{
				for(uint32_t i = 0; i < rwInfo.opCount() && i < opCount; ++i)
				{
					const auto& opInfo = rwInfo.operand(i);
					if(opInfo.isWrite() || opInfo.isReadWrite() || isSecondLoadedReg(inst, i))
					{
						bool valid;
						const auto idx = regIndex(inst->op(i), valid);
						if(valid)
							constants.erase(idx);
					}
				}

				// Memory operations and calls may alias anything; be conservative
				// by invalidating constants stored in registers that may have been loaded from memory
				// Actually, only loads into registers need to invalidate the destination.
				// The above loop already handles that since loads write to a register.
				// But calls invalidate everything.
#ifdef HAVE_ARM64
				if(instId == Inst::kIdBlr || instId == Inst::kIdBl)
					constants.clear();
#else
				if(instId == Inst::kIdCall)
					constants.clear();
#endif
			}

			node = next;
		}

		return folded;
	}

	// The register pool frees up a GP by parking its value in a vector register and pulls it back into
	// some GP when the DSP register is read again. Whenever the source GP still holds that value at the
	// point of the read - which it does about half the time, the pool releases the GP but nothing has
	// claimed it yet - the round trip costs two moves and a cross domain latency where one GP move would
	// do. Rewriting the read to read the GP directly also makes the park itself dead as soon as nothing
	// else reads the vector register, and the DCE pass that follows removes it.
	size_t JitOptimizer::spillCopyPropagation() const
	{
		size_t folded = 0;

		// vector register id -> id of the GP register that still holds the same value, -1 if unknown
		int32_t vecSrc[32];
		bool vecSrcIs64[32]{};

		auto clearAll = [&]()
		{
			for (auto& v : vecSrc)
				v = -1;
		};

		clearAll();

		for(auto* node = m_asm.firstNode(); node;)
		{
			auto* next = node->next();

			// a label may be reached from anywhere, a branch may leave: neither can be tracked through
			if(node->isLabel() || isControlFlow(node))
			{
				clearAll();
				node = next;
				continue;
			}

			if(!node->isInst())
			{
				node = next;
				continue;
			}

			auto* inst = node->as<asmjit::InstNode>();
			const auto instId = inst->id();

#ifdef HAVE_ARM64
			const bool isMoveInst = instId == Inst::kIdFmov_v;
#else
			const bool isMoveInst = instId == Inst::kIdMovq || instId == Inst::kIdMovd;
#endif
			if(isMoveInst && inst->opCount() == 2 && inst->op(0).isReg() && inst->op(1).isReg())
			{
				const auto& dst = inst->op(0).as<asmjit::BaseReg>();
				const auto& src = inst->op(1).as<asmjit::BaseReg>();

				if(dst.isPhysReg() && src.isPhysReg() && dst.id() < 32 && src.id() < 32)
				{
					// GP -> vector: the pool parks a register. Remember where the value came from.
					if(dst.isVec() && src.isGp())
					{
						vecSrc[dst.id()] = static_cast<int32_t>(src.id());
						vecSrcIs64[dst.id()] = src.size() == 8;
						node = next;
						continue;
					}

					// vector -> GP: the pool reads the parked register back
					if(dst.isGp() && src.isVec() && vecSrc[src.id()] >= 0)
					{
						const auto srcGp = static_cast<uint32_t>(vecSrc[src.id()]);

						// A 32 bit transfer zero extends, so only a transfer that is 64 bit on both ends
						// may be replaced by a 64 bit move. Everything else stays a 32 bit move, which
						// zero extends just like the vector round trip it replaces.
						const bool is64 = vecSrcIs64[src.id()] && dst.size() == 8;

						++folded;

						if(is64 && srcGp == dst.id())
						{
							// the value never left the register in the first place
							m_asm.removeNode(node);
							node = next;
							continue;
						}

						inst->setId(Inst::kIdMov);

						if(is64)
						{
							inst->setOp(0, JitReg64(dst.id()));
							inst->setOp(1, JitReg64(srcGp));
						}
						else
						{
							inst->setOp(0, JitReg32(dst.id()));
							inst->setOp(1, JitReg32(srcGp));
						}
					}
				}
			}

			// whatever the instruction writes invalidates both the parked copies of that GP and, if it
			// is a vector register, the note about what it holds
			for(uint32_t i = 0; i < inst->opCount(); ++i)
			{
				if(!inst->op(i).isReg())
					continue;

				const auto& reg = inst->op(i).as<asmjit::BaseReg>();

				if(!reg.isPhysReg() || reg.id() >= 32)
					continue;

				if(reg.isVec())
				{
					vecSrc[reg.id()] = -1;
				}
				else if(reg.isGp())
				{
					for(auto& v : vecSrc)
					{
						if(v == static_cast<int32_t>(reg.id()))
							v = -1;
					}
				}
			}

			node = next;
		}

		return folded;
	}

	bool JitOptimizer::isSideEffectFree(const asmjit::InstNode* _inst, const asmjit::InstRWInfo& _rwInfo) const
	{
		const auto instId = _inst->id();

		// Instructions that access memory have side effects (stores are observable, loads may have side effects)
		for(uint32_t i = 0; i < _inst->opCount(); ++i)
		{
			if(_inst->op(i).isMem())
				return false;
		}

		// Call instructions have side effects
#ifdef HAVE_ARM64
		if(instId == Inst::kIdBlr || instId == Inst::kIdBl)
			return false;
#else
		if(instId == Inst::kIdCall)
			return false;
#endif

		// Branch/jump instructions have side effects (control flow)
		if(isControlFlow(_inst))
			return false;

		// Stack manipulation has side effects
#ifdef HAVE_ARM64
		if(instId == Inst::kIdLdp || instId == Inst::kIdStp)
			return false;
#else
		if(instId == Inst::kIdPush || instId == Inst::kIdPop)
			return false;
#endif

		// System instructions
#ifdef HAVE_ARM64
		if(instId == Inst::kIdBrk || instId == Inst::kIdSvc || instId == Inst::kIdRet)
			return false;
#else
		if(instId == Inst::kIdInt || instId == Inst::kIdRet)
			return false;
#endif

		return true;
	}

	bool JitOptimizer::isControlFlow(const asmjit::BaseNode* _node) const
	{
		if(!_node->isInst())
			return false;

		const auto* inst = _node->as<asmjit::InstNode>();
		const auto instId = inst->id();

		// Check if any operand is a label (branch target)
		for(uint32_t i = 0; i < inst->opCount(); ++i)
		{
			if(inst->op(i).isLabel())
				return true;
		}

#ifdef HAVE_ARM64
		if(instId == Inst::kIdB || instId == Inst::kIdBl || instId == Inst::kIdBlr ||
		   instId == Inst::kIdBr || instId == Inst::kIdRet ||
		   instId == Inst::kIdCbz || instId == Inst::kIdCbnz ||
		   instId == Inst::kIdTbz || instId == Inst::kIdTbnz)
			return true;
#else
		if(instId == Inst::kIdJmp || instId == Inst::kIdCall || instId == Inst::kIdRet)
			return true;
		// x86 conditional jumps are in a range
		if(instId >= Inst::kIdJa && instId <= Inst::kIdJz)
			return true;
#endif

		return false;
	}

	bool JitOptimizer::isConditionalJump(const asmjit::InstNode* _inst)
	{
#ifdef HAVE_ARM64
		return _inst->id() != Inst::kIdB;	// a condition is a part of the id
#else
		return _inst->id() != Inst::kIdJmp;
#endif
	}

	bool JitOptimizer::isExit(const asmjit::InstNode* _inst)
	{
#ifdef HAVE_ARM64
		return _inst->id() == Inst::kIdRet || _inst->id() == Inst::kIdBr || _inst->id() == Inst::kIdB;
#else
		return _inst->id() == Inst::kIdRet || _inst->id() == Inst::kIdJmp;
#endif
	}

	bool JitOptimizer::writesFlags(const asmjit::InstNode* _inst, const asmjit::InstRWInfo& _rwInfo)
	{
		if(_rwInfo.writeFlags() != asmjit::CpuRWFlags::kNone)
			return true;

#ifdef HAVE_ARM64
		// asmjit's queryRWInfo does not report writeFlags for ARM64 flag-setting
		// instructions (cmp, tst, adds, subs, ands, etc.).  Detect them manually.
		const auto instId = _inst->id();
		if(instId == Inst::kIdAdds || instId == Inst::kIdSubs ||
		   instId == Inst::kIdAnds || instId == Inst::kIdBics ||
		   instId == Inst::kIdAdcs || instId == Inst::kIdSbcs ||
		   instId == Inst::kIdCmp  || instId == Inst::kIdCmn  ||
		   instId == Inst::kIdTst  ||
		   instId == Inst::kIdCcmp || instId == Inst::kIdCcmn)
			return true;
#endif

		return false;
	}

	bool JitOptimizer::readsFlags(const asmjit::InstNode* _inst, const asmjit::InstRWInfo& _rwInfo)
	{
		if(_rwInfo.readFlags() != asmjit::CpuRWFlags::kNone)
			return true;

#ifdef HAVE_ARM64
		// asmjit may not report readFlags for ARM64 conditional instructions.
		const auto instId = _inst->id();
		if(instId == Inst::kIdCsel  || instId == Inst::kIdCsinc ||
		   instId == Inst::kIdCsinv || instId == Inst::kIdCsneg ||
		   instId == Inst::kIdCset  || instId == Inst::kIdCsetm ||
		   instId == Inst::kIdCinc  || instId == Inst::kIdCinv  ||
		   instId == Inst::kIdCneg  ||
		   instId == Inst::kIdCcmp  || instId == Inst::kIdCcmn)
			return true;
#endif

		return false;
	}
}
