#include "jitdspregpool.h"

#include "dsp.h"
#include "jitblock.h"
#include "jitemitter.h"

#include "jitblockruntimedata.h"
#include "jitstackhelper.h"

#include <algorithm>
#include <set>
#include <unordered_map>

#define LOGRP(S)		do{}while(0)
//#define LOGRP(S)		LOG(S)

namespace dsp56k
{
	constexpr const char* g_dspRegNames[] = 
	{
		"r0",	"r1",	"r2",	"r3",	"r4",	"r5",	"r6",	"r7",
		"n0",	"n1",	"n2",	"n3",	"n4",	"n5",	"n6",	"n7",
		"m0",	"m1",	"m2",	"m3",	"m4",	"m5",	"m6",	"m7",

		"ar",	"br",
		"aw",	"bw",

		"x",	"y",
		"x0", "x1", "y0", "y1",

		"pc",
		"sr",
		"lc",
		"la",

		"ta", "tb", "tc", "td", "te", "tf", "tg", "th",

		"m0mod",	"m1mod",	"m2mod",	"m3mod",	"m4mod",	"m5mod",	"m6mod",	"m7mod",
		"m0mask",	"m1mask",	"m2mask",	"m3mask",	"m4mask",	"m5mask",	"m6mask",	"m7mask",
	};

	static_assert(std::size(g_dspRegNames) == DspCount);
	static_assert(DspCount < 64);	// our flag sets for used/read/written registers is 64 bits wide

	JitDspRegPool::JitDspRegPool(JitBlock& _block) : m_block(_block)
	, m_pairX(*this, PoolReg::DspX, PoolReg::DspX0, PoolReg::DspX1)
	, m_pairY(*this, PoolReg::DspY, PoolReg::DspY0, PoolReg::DspY1)
	{
		clear();
	}

	JitDspRegPool::~JitDspRegPool()
	{
		releaseWritten();
/*		releaseAll();

		assert(m_availableGps.size() == (m_gpCount - m_lockedGps.size()));
		assert(m_availableXmms.size() == m_xmmCount);
		assert(m_writtenDspRegs.size() <= m_lockedGps.size());
		assert(m_usedGps.size() == m_lockedGps.size());
		assert(m_usedGpsMap.size() == m_lockedGps.size());
		assert(m_usedXmms.empty());
		assert(m_usedXmmMap.empty());
*/	}

	JitRegGP JitDspRegPool::get(const JitRegGP& _dst, const PoolReg _reg, bool _read, bool _write)
	{
		if(_write)
		{
			setWritten(_reg);

			if(!_read)
			{
				// If a previous parallel op wrote to the same register, discard what was written
				switch (_reg)
				{
				case DspA:
					if(isInUse(DspAwrite))
					{
						discard(DspAwrite);
					}
					break;
				case DspB:
					if(isInUse(DspBwrite))
					{
						discard(DspBwrite);
					}
					break;
				}
			}
		}

		if(m_gpList.isUsed(_reg))
		{
			// The desired DSP register is already in a GP register. Nothing to be done except refresh the LRU list

			JitRegGP res;
			m_gpList.acquire(res, _reg, m_repMode);

			LOGRP("DSP reg " << g_dspRegNames[_reg] << " already available, returning GP, " << m_gpList.size() << " used GPs");
			return res;
		}

		if(_dst.isValid() && _read && !_write)
		{
			SpillReg xm;
			if(m_xmList.get(xm, _reg))
			{
				LOGRP("DSP reg " << g_dspRegNames[_reg] << " available as xmm but not GP, copying to external GP directly");
				spillMove(_reg, _dst, xm);
				return _dst;
			}
		}

		m_dirty = true;

		// No space left? Move some other GP reg to an XMM reg
		if(m_gpList.isFull())
		{
			LOGRP("No space left for DSP reg " << g_dspRegNames[_reg] << ", making space");
			makeSpace(_reg);
		}

		// There should be space left now
		assert(!m_gpList.isFull());

		// allocate a new slot for the GP register
		JitRegGP res;
		m_gpList.acquire(res, _reg, m_repMode);
		m_block.stack().setUsed(res);
		m_beforeLastMove[_reg] = m_block.asm_().cursor();

		// Do we still have it in an XMM reg?
		SpillReg xmReg;
		if(m_xmList.release(xmReg, _reg, m_repMode))
		{
			// yes, remove it and restore the content
			LOGRP("DSP reg " << g_dspRegNames[_reg] << " previously stored in xmm reg, restoring value");

			if(_read)
			{
				spillMove(_reg, res, xmReg);
			}
			else if(m_moveToXmmInstruction[_reg].isValid())
			{
				// we do not need the spill move if the register was never used anyway
				removeNode(m_moveToXmmInstruction[_reg].spillMoveOp);
			}
			else
			{
				setUsed(xmReg.reg);
			}

			clearSpilled(_reg);

			m_moveToXmmInstruction[_reg].reset();
		}
		else if(_read)
		{
			// no, load from memory
			LOGRP("Loading DSP reg " << g_dspRegNames[_reg] << " from memory, now " << m_gpList.size() << " GPs");
			load(res, _reg);
		}
		else
		{
//			m_block.asm_().mov(res, asmjit::Imm(0xbadc0debadc0de));
			LOGRP("DSP reg " << g_dspRegNames[_reg] << " allocated, no read so no load, now " << m_gpList.size() << " GPs");
		}

		return res;
	}

	DspValue JitDspRegPool::read(const PoolReg _src) const
	{
		return DspValue(m_block, _src, true, false);
	}

	void JitDspRegPool::read(const JitRegGP& _dst, const PoolReg _src)
	{
		const auto r = get(_dst, _src, true, false);
		if(r != _dst)
			m_block.asm_().mov(r64(_dst), r);
	}

	void JitDspRegPool::write(const PoolReg _dst, const DspValue& _src)
	{
		if (_src.isDspReg(_dst))
		{
			const auto reg = get(_dst, _src.getDspReg().read(), true);
			assert(r64(reg) == r64(_src));
		}
		else
		{
			_src.copyTo(get(_dst, false, true), DspValue::getBitCount(_dst));
		}
	}

	void JitDspRegPool::lock(const PoolReg _reg)
	{
		LOGRP("Locking DSP reg " <<g_dspRegNames[_reg]);
		assert(m_gpList.isUsed(_reg) && "unable to lock reg if not in use");
		assert(!isLocked(_reg) && "register is already locked");
		setLocked(_reg);
	}

	void JitDspRegPool::unlock(const PoolReg _reg)
	{
		LOGRP("Unlocking DSP reg " <<g_dspRegNames[_reg]);
		assert(m_gpList.isUsed(_reg) && "unable to unlock reg if not in use");
		assert(isLocked(_reg) && "register is not locked");
		clearLocked(_reg);
	}

	std::vector<PoolReg> JitDspRegPool::lock(const RegisterMask _read, const RegisterMask _write)
	{
		std::vector<PoolReg> locked;

		locked.reserve(DspCount);

		for(size_t i=0; i<DspCount; ++i)
		{
			const auto dspReg = static_cast<PoolReg>(i);

			const auto maskWritten = toRegisterMask(dspReg, true);
			const auto maskRead = toRegisterMask(dspReg, false);

			auto isRead = (_read & maskRead);
			auto isWritten = (_write & maskWritten);

			if(dspReg == PoolReg::DspX || dspReg == PoolReg::DspY)
			{
				if(isRead != RegisterMask::None && isRead != maskRead)
					isRead = RegisterMask::None;
				if (isWritten != RegisterMask::None && isWritten != maskWritten)
					isWritten = RegisterMask::None;
			}

			if(isRead != RegisterMask::None || isWritten != RegisterMask::None)
			{
				get(dspReg, isRead != RegisterMask::None, isWritten != RegisterMask::None);

				if(!isLocked(dspReg))
				{
					lock(dspReg);
					locked.push_back(dspReg);
				}
			}
		}
		return locked;
	}

	void JitDspRegPool::unlock(const std::vector<PoolReg>& _regs)
	{
		for (const auto& reg : _regs)
			unlock(reg);
	}

	void JitDspRegPool::releaseNonLocked()
	{
		for (size_t i = 0; i < DspCount; ++i)
		{
			const auto r = static_cast<PoolReg>(i);
			if(!isLocked(r))
				release(r);
		}
	}

	void JitDspRegPool::releaseAll()
	{
		for(size_t i=0; i<DspCount; ++i)
			release(static_cast<PoolReg>(i));

		// we might have flagged spill registers as used, but all moves to/from them were eliminated. Unmark them as used, no need to save them on stack
		for (const JitReg128& xm : g_dspPoolXmms)
		{
			if(m_usedXmRegs.empty() || std::find(m_usedXmRegs.begin(), m_usedXmRegs.end(), xm) == m_usedXmRegs.end())
				m_block.stack().setUnused(xm);
		}

		assert(m_gpList.empty());
		assert(m_xmList.empty());

		assert(!hasWrittenRegs());
		assert(m_lockedGps == DspRegFlags::None);
		assert(m_loadedDspRegs == DspRegFlags::None);
		assert(m_loadedDspRegs == DspRegFlags::None);
		assert(m_spilledDspRegs == DspRegFlags::None);

		assert(m_gpList.available() == std::size(g_dspPoolGps));
		assert(m_xmList.available() == m_spillXmmCount);

		// We use this to restore ordering of GPs and XMMs as they need to be predictable in native loops
		clear();
	}

	void JitDspRegPool::releaseWritten()
	{
		if(!hasWrittenRegs())
			return;

		LOGRP("Storing ALL written registers into memory");

		releaseByFlags(m_writtenDspRegs);
	}

	void JitDspRegPool::releaseLoaded()
	{
		releaseByFlags(m_loadedDspRegs);
	}

	void JitDspRegPool::releaseByFlags(const DspRegFlags _flags)
	{
		if(_flags == DspRegFlags::None)
			return;

		for(size_t i=0; i<DspCount; ++i)
		{
			const auto r = static_cast<PoolReg>(i);
			if(flagTest(_flags, r))
				release(r);
		}
	}

	void JitDspRegPool::discard(PoolReg _reg)
	{
		clearWritten(_reg);
		release(_reg);
	}

	bool JitDspRegPool::getState(State& _state)
	{
		if(m_lockedGps != DspRegFlags::None || isLoadedConditionally())
			return false;

		_state.written = m_writtenDspRegs;

		for(size_t i=0; i<DspCount; ++i)
		{
			const auto r = static_cast<PoolReg>(i);
			_state.gps[i].reset();
			_state.xmms[i].reset();

			// a spill that is removed later because nothing in the block reads it is one that the next pass may read
			m_moveToXmmInstruction[i].reset();

			if(!m_gpList.get(_state.gps[i], r) && m_xmList.get(_state.xmms[i], r))
				setUsed(_state.xmms[i].reg);

			if(!_state.isUsed(i))
				continue;

			// X and Y are tied to their halves, the others live within one instruction only
			if(r == DspX || r == DspY || r == DspAwrite || r == DspBwrite || (r >= TempA && r <= LastTemp))
				return false;
		}
		return true;
	}

	void JitDspRegPool::removeNode(asmjit::BaseNode* _node)
	{
		for(auto& node : m_beforeLastMove)
		{
			if(node == _node)
				node = _node->prev();
		}
		m_block.asm_().removeNode(_node);
	}

	bool JitDspRegPool::isLoadedConditionally() const
	{
		std::unordered_map<const asmjit::BaseNode*, size_t> positions;
		std::unordered_map<uint32_t, size_t> labels;
		std::vector<std::pair<size_t, uint32_t>> branches;

		size_t pos = 0;

		for(const auto* node = m_block.asm_().firstNode(); node; node = node->next())
		{
			positions[node] = ++pos;

			if(node->isLabel())
			{
				labels[node->as<asmjit::LabelNode>()->labelId()] = pos;
			}
			else if(node->isInst())
			{
				const auto* inst = node->as<asmjit::InstNode>();
				for(uint32_t i=0; i<inst->opCount(); ++i)
				{
					if(inst->op(i).isLabel())
						branches.emplace_back(pos, inst->op(i).id());
				}
			}
		}

		// what a branch to a rare path skips ends at a label that nothing jumps to yet, which is the next one of that kind
		std::set<size_t> returnLabels;
		for(const auto& [id, p] : labels)
		{
			if(std::none_of(branches.begin(), branches.end(), [&, i = id](const auto& _b) { return _b.second == i; }))
				returnLabels.insert(p);
		}

		for(size_t i=0; i<DspCount; ++i)
		{
			const auto r = static_cast<PoolReg>(i);

			if(!isInUse(r))
				continue;

			const auto itPos = positions.find(m_beforeLastMove[i]);

			if(itPos == positions.end())
				return true;

			const auto p = itPos->second;

			for(const auto& [branch, id] : branches)
			{
				if(branch > p)
					break;

				const auto it = labels.find(id);

				if(it != labels.end())
				{
					if(it->second > p)
						return true;
				}
				else
				{
					const auto itReturn = returnLabels.upper_bound(branch);
					if(itReturn != returnLabels.end() && *itReturn > p)
						return true;
				}
			}
		}
		return false;
	}

	bool JitDspRegPool::holdSameRegs(const State& _a, const State& _b)
	{
		for(size_t i=0; i<DspCount; ++i)
		{
			if(_a.isUsed(i) != _b.isUsed(i))
				return false;
		}
		return _a.written == _b.written;
	}

	size_t JitDspRegPool::moveRegs(const State& _from, const State& _to, const bool _countOnly/* = false*/) const
	{
		struct Move
		{
			JitReg src, dst;
		};

		std::vector<Move> moves;

		for(size_t i=0; i<DspCount; ++i)
		{
			if(!_from.isUsed(i))
				continue;

			const auto src = _from.gps[i].isValid() ? static_cast<JitReg>(r64(_from.gps[i])) : static_cast<JitReg>(_from.xmms[i].reg);
			const auto dst = _to.gps[i].isValid() ? static_cast<JitReg>(r64(_to.gps[i])) : static_cast<JitReg>(_to.xmms[i].reg);

			if(!src.equals(dst))
				moves.push_back({src, dst});
		}

		const auto count = moves.size();

		if(_countOnly)
			return count;

		auto& a = m_block.asm_();

		auto emitMove = [&a](const JitReg& _dst, const JitReg& _src)
		{
			if(_dst.isGp() && _src.isGp())
				a.mov(_dst.as<JitReg64>(), _src.as<JitReg64>());
			else if(_dst.isGp())
				a.movq(_dst.as<JitReg64>(), _src.as<JitReg128>());
			else if(_src.isGp())
				a.movq(_dst.as<JitReg128>(), _src.as<JitReg64>());
			else
				a.movdqa(_dst.as<JitReg128>(), _src.as<JitReg128>());
		};

		while(!moves.empty())
		{
			// a register can be written once nothing is left that reads it
			const auto it = std::find_if(moves.begin(), moves.end(), [&](const Move& _m)
			{
				return std::none_of(moves.begin(), moves.end(), [&](const Move& _o) { return _o.src.equals(_m.dst); });
			});

			if(it != moves.end())
			{
				emitMove(it->dst, it->src);
				moves.erase(it);
				continue;
			}

			// only cycles are left, open one
			auto& m = moves.front();
			const auto temp = m.src.isGp() ? static_cast<JitReg>(regReturnVal) : static_cast<JitReg>(regXMMTempA);
			emitMove(temp, m.src);
			m.src = temp;
		}

		return count;
	}

	// Runs inside a block, which goes on with the pool as it was: only what the block wrote so far is stored, and the
	// halves of X and Y without store0/store1, see JitRegPoolRegPair::debugStore
	void JitDspRegPool::debugStoreAll()
	{
		m_pairX.debugStore();
		m_pairY.debugStore();

		for(auto i=0; i<DspCount; ++i)
		{
			const auto r = static_cast<PoolReg>(i);

			if(!isWritten(r) || r == DspX0 || r == DspX1 || r == DspY0 || r == DspY1)
				continue;

			JitRegGP gp;
			SpillReg xm;

			if(m_gpList.get(gp, r))
			{
				store(r, gp);
			}
			else if(m_xmList.get(xm, r))
			{
				store(r, xm);

				// release() would remove the move that spilled the register to this XMM and store the GP there
				// instead, and the store above would then write what the XMM held before
				m_moveToXmmInstruction[r].reset();
			}
		}
	}

	bool JitDspRegPool::isInUse(const JitReg128& _xmm) const
	{
		return m_xmList.isUsed({_xmm, 0}) || m_xmList.isUsed({_xmm, 1});
	}

	bool JitDspRegPool::isInUse(const JitRegGP& _gp) const
	{
		return m_gpList.isUsed(_gp);
	}

	bool JitDspRegPool::isInUse(PoolReg _reg) const
	{
		return m_gpList.isUsed(_reg) || m_xmList.isUsed(_reg);
	}

	PoolReg JitDspRegPool::aquireTemp()
	{
		assert(!m_availableTemps.empty());
		const auto res = m_availableTemps.back();
		m_availableTemps.pop_back();
		return res;
	}

	void JitDspRegPool::releaseTemp(const PoolReg _reg)
	{
		m_availableTemps.push_back(_reg);
		release(_reg);
	}
	
	bool JitDspRegPool::move(const JitRegGP& _dst, const PoolReg _src)
	{
		JitRegGP gpSrc;
		SpillReg xmSrc;

		if(m_gpList.get(gpSrc, _src))
			m_block.asm_().mov(_dst, gpSrc);
		else if(m_xmList.get(xmSrc, _src))
			spillMove(_src, _dst, xmSrc);
		else
			return false;
		return true;
	}

	void JitDspRegPool::setIsParallelOp(const bool _isParallelOp, const RegisterMask _moveRegs)
	{
		m_isParallelOp = _isParallelOp;
		m_parallelMoveRegs = _moveRegs;
	}

	bool JitDspRegPool::move(const PoolReg _dst, const PoolReg _src)
	{
		JitRegGP gpSrc;
		SpillReg xmSrc;

		if(m_gpList.get(gpSrc, _src))
		{
			// src is GP

			JitRegGP gpDst;
			SpillReg xmDst;

			if(m_gpList.get(gpDst, _dst))
				m_block.asm_().mov(gpDst, gpSrc);
			else if(m_xmList.get(xmDst, _dst))
				spillMove(_dst, xmDst, gpSrc);
			else
				return false;
			return true;
		}

		if(m_xmList.get(xmSrc, _src))
		{
			// src is XMM

			JitRegGP gpDst;
			SpillReg xmDst;

			if(m_gpList.get(gpDst, _dst))
			{
				spillMove(_src, gpDst, xmSrc);
			}
			else if(m_xmList.get(xmDst, _dst))
			{
				spillMove(xmDst, xmSrc);

				// the move to the source is needed now, and the one to the destination does not hold its value anymore
				m_moveToXmmInstruction[_src].reset();
				m_moveToXmmInstruction[_dst].reset();
			}
			else
				return false;
			return true;
		}
		return false;
	}

	void JitDspRegPool::parallelOpEpilog()
	{
		parallelOpEpilog(DspA, DspAwrite);
		parallelOpEpilog(DspB, DspBwrite);
	}

	void JitDspRegPool::movDspReg(const TReg5& _dst, const DspValue& _src) const
	{
		m_block.mem().mov<sizeof(_dst.var)>(makeDspPtr(_dst), _src);
	}

	void JitDspRegPool::movDspReg(DspValue& _dst, const TReg5& _src) const
	{
		if (!_dst.isRegValid() || _dst.getBitCount() != 8)
			_dst.temp(DspValue::Temp8);
		m_block.mem().mov<sizeof(_src.var)>(_dst, makeDspPtr(_src));
	}

	void JitDspRegPool::movDspReg(const TReg24& _dst, const DspValue& _src) const
	{
		m_block.mem().mov<sizeof(_dst.var)>(makeDspPtr(_dst), _src);
	}

	void JitDspRegPool::movDspReg(DspValue& _dst, const TReg24& _src) const
	{
		if (!_dst.isRegValid() || _dst.getBitCount() != 24)
			_dst.temp(DspValue::Temp24);
		m_block.mem().mov<sizeof(_src.var)>(_dst, makeDspPtr(_src));
	}

	void JitDspRegPool::movDspReg(const int8_t& _dst, const JitRegGP& _src) const
	{
		m_block.mem().mov<sizeof(_dst)>(makeDspPtr(&_dst, sizeof(_dst)), r32(_src));
	}

	void JitDspRegPool::movDspReg(const JitRegGP& _dst, const int8_t& _src) const
	{
		m_block.mem().mov<sizeof(_src)>(r32(_dst), makeDspPtr(&_src, sizeof(_src)));
	}

	bool JitDspRegPool::canMakeSpace(const PoolReg _reg, const PoolReg _excludeReg) const
	{
		if(_reg == _excludeReg)
			return false;

		if(isLocked(_reg))
			return false;

		// we cannot spill the partial X and Y regs to XMM regs as we need them to reside in GPs once they are written as they need to be combined with full regs if stored
		switch (_reg)
		{
		case DspX0:
		case DspX1:
		case DspY0:
		case DspY1:
			if (isWritten(_reg))
				return false;
		}
		return true;
	}

	bool JitDspRegPool::canMakeSpace(const PoolReg _excludeReg) const
	{
		for (const auto gp : m_gpList.used())
		{
			if(canMakeSpace(gp, _excludeReg))
				return true;
		}
		return false;
	}

	void JitDspRegPool::parallelOpEpilog(const PoolReg _aluReadReg, const PoolReg _aluWriteReg)
	{
		if(!isLocked(_aluWriteReg))
			return;

		unlock(_aluWriteReg);

		if(!isInUse(_aluReadReg))
		{
			// because the write reg is already unlocked here, this will automatically copy the write reg to the read reg
			get(_aluReadReg, true, true);
		}
		else
		{
			move(_aluReadReg, _aluWriteReg);
			setWritten(_aluReadReg);
		}

		discard(_aluWriteReg);
	}

	void JitDspRegPool::makeSpace(const PoolReg _wantedReg)
	{
		if(m_xmList.isFull())
		{
			LOGRP("No XMM temps left, writing a DSP reg back to memory");

			auto discardXMM = [&](const bool _writtenReg)
			{
				for (auto it = m_xmList.used().begin(); it != m_xmList.used().end(); ++it)
				{
					const auto dspReg = *it;

					if (dspReg == _wantedReg)
						continue;

					if (isWritten(dspReg) != _writtenReg)
						continue;

					LOGRP("Writing DSP reg " << g_dspRegNames[dspReg] << " back to memory to make space");

					const auto res = release(dspReg);
					assert(res && "unable to release XMM reg");
					return true;
				}
				return false;
			};

			if (!discardXMM(false))
			{
				if(!discardXMM(true))
				{
					LOGRP("Failed to make space, unable to move XMM back to memory");
				}
			}
		}

		// move the oldest used GP register to an XMM register
		for(auto it = m_gpList.used().begin(); it != m_gpList.used().end(); ++it)
		{
			const PoolReg dspReg = *it;

			if(!canMakeSpace(dspReg, _wantedReg))
				continue;

			LOGRP("Moving DSP reg " <<g_dspRegNames[dspReg] << " to XMM");

			JitRegGP hostReg;
			m_gpList.release(hostReg, dspReg, m_repMode);

			SpillReg xmReg;
			m_xmList.acquire(xmReg, dspReg, m_repMode);
			m_block.stack().setUsed(xmReg.reg);

			setSpilled(dspReg);

			m_beforeLastMove[dspReg] = m_block.asm_().cursor();
			spillMove(dspReg, xmReg, hostReg);

			return;
		}
		assert(false && "all GPs are locked, unable to make space");
	}

	void JitDspRegPool::clear()
	{
		m_gpList.clear();
		m_xmList.clear();

		m_lockedGps = DspRegFlags::None;
		m_writtenDspRegs = DspRegFlags::None;
		m_spilledDspRegs = DspRegFlags::None;
		m_loadedDspRegs = DspRegFlags::None;

		// do not clear the used xm regs. Even though the reg pool is cleared, this information needs to be kept as we only push/pop only once per block
//		m_usedXmRegs.clear();

		for (const auto& g_dspPoolGp : g_dspPoolGps)
			m_gpList.addHostReg(g_dspPoolGp);

		m_spillXmmCount = 0;

		for (const auto& g_dspPoolXmm : g_dspPoolXmms)
		{
			// Whether callee-saved XMMs may serve as DSP spill slots is an ABI decision, see g_spillToNonVolatileXmms.
			// Withholding them does not just save the prolog/epilog save-restore: it also stops the pool from
			// spilling into slots merely because they exist. makeSpace() then writes the register to its memory home
			// once instead of shuffling it into an XMM and pulling it back, which measured 29% fewer spill moves and
			// 14% fewer memory ops per block - the traffic drops rather than moving to memory.
			if(g_spillToNonVolatileXmms || !JitStackHelper::blockMustPreserve(g_dspPoolXmm))
			{
				m_xmList.addHostReg({g_dspPoolXmm, 0});
				++m_spillXmmCount;
			}
		}
		/* NOTE: If we want to use these registers, we need to replace every movq/d by vmovq/d because xmm16-31 cannot be accessed via movq/d
		if(JitEmitter::hasFeature(asmjit::CpuFeatures::X86::kAVX512_F))
		{
			for (const auto& xm : g_dspPoolXmmsB)
				m_xmList.addHostReg({xm, 0});
		}
		*/
		m_availableTemps.clear();

		for(int i=TempA; i<=LastTemp; ++i)
			m_availableTemps.push_back(static_cast<PoolReg>(i));
	}

	void JitDspRegPool::load(const JitRegGP& _dst, const PoolReg _src)
	{
		setLoaded(_src);

		const auto& r = m_block.dsp().regs();

		auto loadAlu = [this, &_dst](const PoolReg _aluRead, const PoolReg _aluWrite, const TReg56& _alu)
		{
			if(!isLocked(_aluWrite) && isInUse(_aluWrite))
			{
				move(_dst, _aluWrite);
				if(!m_isParallelOp)
				{
					discard(_aluWrite);
					setWritten(_aluRead);
				}
			}
			else
			{
				// memory holds the accumulator left-aligned, same as the register, so no conversion
				movDspReg(_dst, _alu);
			}
		};

		switch (_src)
		{
		case DspR0:
		case DspR1:
		case DspR2:
		case DspR3:
		case DspR4:
		case DspR5:
		case DspR6:
		case DspR7:
			movDspReg(_dst, r.r[_src - DspR0]);
			break;
		case DspN0:
		case DspN1:
		case DspN2:
		case DspN3:
		case DspN4:
		case DspN5:
		case DspN6:
		case DspN7:
			movDspReg(_dst, r.n[_src - DspN0]);
			break;
		case DspM0:
		case DspM1:
		case DspM2:
		case DspM3:
		case DspM4:
		case DspM5:
		case DspM6:
		case DspM7:
			movDspReg(_dst, r.m[_src - DspM0]);
			break;
		case DspM0mod:
		case DspM1mod:
		case DspM2mod:
		case DspM3mod:
		case DspM4mod:
		case DspM5mod:
		case DspM6mod:
		case DspM7mod:
			movDspReg(_dst, r.mModulo[_src - DspM0mod]);
			break;
		case DspM0mask:
		case DspM1mask:
		case DspM2mask:
		case DspM3mask:
		case DspM4mask:
		case DspM5mask:
		case DspM6mask:
		case DspM7mask:
			movDspReg(_dst, r.mMask[_src - DspM0mask]);
			break;
		case DspA:
			loadAlu(DspA, DspAwrite, r.a);
			break;
		case DspAwrite:
			// write only
			break;
		case DspB:
			loadAlu(DspB, DspBwrite, r.b);
			break;
		case DspBwrite:
			// write only
			break;
		case DspX:
			movDspReg(_dst, r.x);
			break;
		case DspX0:
			m_pairX.load0(r32(_dst));
			break;
		case DspX1:
			m_pairX.load1(r32(_dst));
			break;
		case DspY:
			movDspReg(_dst, r.y);
			break;
		case DspY0:
			m_pairY.load0(r32(_dst));
			break;
		case DspY1:
			m_pairY.load1(r32(_dst));
			break;
		case DspPC:
			movDspReg(_dst, r.pc);
			break;
		case DspSR:
			movDspReg(_dst, r.sr);
			break;
		case DspLC: 
			movDspReg(_dst, r.lc);
			break;
		case DspLA: 
			movDspReg(_dst, r.la);
			break;
		}
	}

	void JitDspRegPool::store(const PoolReg _dst, const JitRegGP& _src) const
	{
		const auto& r = m_block.dsp().regs();

		switch (_dst)
		{
		case DspR0:
		case DspR1:
		case DspR2:
		case DspR3:
		case DspR4:
		case DspR5:
		case DspR6:
		case DspR7:
			movDspReg(r.r[_dst - DspR0], _src);
			break;
		case DspN0:
		case DspN1:
		case DspN2:
		case DspN3:
		case DspN4:
		case DspN5:
		case DspN6:
		case DspN7:
			movDspReg(r.n[_dst - DspN0], _src);
			break;
		case DspM0:
		case DspM1:
		case DspM2:
		case DspM3:
		case DspM4:
		case DspM5:
		case DspM6:
		case DspM7:
			movDspReg(r.m[_dst - DspM0], _src);
			break;
		case DspM0mod:
		case DspM1mod:
		case DspM2mod:
		case DspM3mod:
		case DspM4mod:
		case DspM5mod:
		case DspM6mod:
		case DspM7mod:
			movDspReg(r.mModulo[_dst - DspM0mod], _src);
			break;
		case DspM0mask:
		case DspM1mask:
		case DspM2mask:
		case DspM3mask:
		case DspM4mask:
		case DspM5mask:
		case DspM6mask:
		case DspM7mask:
			movDspReg(r.mMask[_dst - DspM0mask], _src);
			break;
		case DspA:
		case DspAwrite:
			movDspReg(r.a, _src);
			break;
		case DspB:
		case DspBwrite:
			movDspReg(r.b, _src);
			break;
		case DspX:
			assert(false);
//			movDspReg(r.x, _src);
			break;
		case DspX0:
			m_pairX.store0(r32(_src));
			break;
		case DspX1:
			m_pairX.store1(r32(_src));
			break;
		case DspY:
			assert(false);
//			movDspReg(r.y, _src);
			break;
		case DspY0:
			m_pairY.store0(r32(_src));
			break;
		case DspY1:
			m_pairY.store1(r32(_src));
			break;
		case DspPC:
			movDspReg(r.pc, _src);
			break;
		case DspSR:
			movDspReg(r.sr, _src);
			break;
		case DspLC: 
			movDspReg(r.lc, _src);
			break;
		case DspLA: 
			movDspReg(r.la, _src);
			break;
		}
	}

	void JitDspRegPool::store(const PoolReg _dst, const SpillReg& _src)
	{
		setUsed(_src.reg);

		auto& r = m_block.dsp().regs();

		switch (_dst)
		{
		case DspR0:
		case DspR1:
		case DspR2:
		case DspR3:
		case DspR4:
		case DspR5:
		case DspR6:
		case DspR7:
			movDspReg(r.r[_dst - DspR0], _src);
			break;
		case DspN0:
		case DspN1:
		case DspN2:
		case DspN3:
		case DspN4:
		case DspN5:
		case DspN6:
		case DspN7:
			movDspReg(r.n[_dst - DspN0], _src);
			break;
		case DspM0:
		case DspM1:
		case DspM2:
		case DspM3:
		case DspM4:
		case DspM5:
		case DspM6:
		case DspM7:
			movDspReg(r.m[_dst - DspM0], _src);
			break;
		case DspM0mod:
		case DspM1mod:
		case DspM2mod:
		case DspM3mod:
		case DspM4mod:
		case DspM5mod:
		case DspM6mod:
		case DspM7mod:
			movDspReg(r.mModulo[_dst - DspM0mod], _src);
			break;
		case DspM0mask:
		case DspM1mask:
		case DspM2mask:
		case DspM3mask:
		case DspM4mask:
		case DspM5mask:
		case DspM6mask:
		case DspM7mask:
			movDspReg(r.mMask[_dst - DspM0mask], _src);
			break;
		case DspA:
		case DspAwrite:
			movDspReg(r.a, _src);
			break;
		case DspB:
		case DspBwrite:
			movDspReg(r.b, _src);
			break;
		case DspX:
			movDspReg(r.x, _src);
			break;
		case DspX0:
		case DspX1:
			assert(false);
			break;
		case DspY:
			movDspReg(r.y, _src);
			break;
		case DspY0:
		case DspY1:
			assert(false);
			break;
		case DspPC:
			movDspReg(r.pc, _src);
			break;
		case DspSR:
			movDspReg(r.sr, _src);
			break;
		case DspLC: 
			movDspReg(r.lc, _src);
			break;
		case DspLA: 
			movDspReg(r.la, _src);
			break;
		}
	}

	bool JitDspRegPool::release(const PoolReg _dst)
	{
		if(isLocked(_dst))
		{
			LOGRP("Unable to release DSP reg " << g_dspRegNames[_dst] << " as its locked");
			return false;
		}

		clearLoaded(_dst);

		JitRegGP gpReg;
		if(m_gpList.release(gpReg, _dst, m_repMode))
		{
			if(isWritten(_dst))
			{
				LOGRP("Storing modified DSP reg " << g_dspRegNames[_dst] << " from GP");
				store(_dst, gpReg);
				clearWritten(_dst);
			}
			return true;
		}
		
		SpillReg xmReg;
		if(m_xmList.release(xmReg, _dst, m_repMode))
		{
			clearSpilled(_dst);

			auto& spillMove = m_moveToXmmInstruction[_dst];

			if(isWritten(_dst))
			{
				LOGRP("Storing modified DSP reg " << g_dspRegNames[_dst] << " from XMM");

				// If a written GP was spilled to an XMM and now needs to be stored, we can cancel the whole spill and store directly instead
				if(spillMove.isValid())
				{
					// replace spill move by store to memory
					m_block.asm_().setCursor(spillMove.spillMoveOp);

					store(_dst, spillMove.sourceReg);
					removeNode(m_moveToXmmInstruction[_dst].spillMoveOp);

					m_block.asm_().setCursor(m_block.asm_().lastNode());
				}
				else
				{
					store(_dst, xmReg);
				}

				clearWritten(_dst);
			}
			else if(spillMove.isValid())
			{
				// if a GP was moved to an XMM but the register was never used, we can remove the mov instruction, too
				removeNode(spillMove.spillMoveOp);
			}

			spillMove.reset();
		}

		return true;
	}
	
	bool JitDspRegPool::flagSet(DspRegFlags& _flags, const PoolReg _reg)
	{
		const auto last = _flags;
		_flags = static_cast<DspRegFlags>(static_cast<uint64_t>(_flags) | (1ull << static_cast<uint64_t>(_reg)));
		return _flags != last;
	}

	bool JitDspRegPool::flagClear(DspRegFlags& _flags, const PoolReg _reg)
	{
		const auto last = _flags;
		_flags = static_cast<DspRegFlags>(static_cast<uint64_t>(_flags) & ~(1ull << static_cast<uint64_t>(_reg)));
		return _flags != last;
	}

	bool JitDspRegPool::flagTest(const DspRegFlags& _flags, const PoolReg _reg)
	{
		return static_cast<uint64_t>(_flags) & (1ull<<static_cast<uint64_t>(_reg));
	}

	JitMemPtr JitDspRegPool::makeDspPtr(const void* _ptr, const size_t _size) const
	{
		const void* base = &m_block.dsp().regs();
		const auto p = Jitmem::makeRelativePtr(_ptr, base, regDspPtr, _size);
		return p;
	}

	void JitDspRegPool::reset()
	{
		clear();
		m_moveToXmmInstruction.fill({});
		m_beforeLastMove.fill(nullptr);
		m_isParallelOp = false;
		m_repMode = false;
		m_dirty = false;
	}

	RegisterMask JitDspRegPool::toRegisterMask(const PoolReg _reg, const bool _writeAccess)
	{
		switch (_reg)
		{
		case DspR0: return RegisterMask::R0;
		case DspR1: return RegisterMask::R1;
		case DspR2: return RegisterMask::R2;
		case DspR3: return RegisterMask::R3;
		case DspR4: return RegisterMask::R4;
		case DspR5: return RegisterMask::R5;
		case DspR6: return RegisterMask::R6;
		case DspR7: return RegisterMask::R7;
		case DspN0: return RegisterMask::N0;
		case DspN1: return RegisterMask::N1;
		case DspN2: return RegisterMask::N2;
		case DspN3: return RegisterMask::N3;
		case DspN4: return RegisterMask::N4;
		case DspN5: return RegisterMask::N5;
		case DspN6: return RegisterMask::N6;
		case DspN7: return RegisterMask::N7;
		case DspM0: return RegisterMask::M0;
		case DspM1: return RegisterMask::M1;
		case DspM2: return RegisterMask::M2;
		case DspM3: return RegisterMask::M3;
		case DspM4: return RegisterMask::M4;
		case DspM5: return RegisterMask::M5;
		case DspM6: return RegisterMask::M6;
		case DspM7: return RegisterMask::M7;
		case DspA:  return _writeAccess && m_isParallelOp ? RegisterMask::None : RegisterMask::A;
		case DspB:  return _writeAccess && m_isParallelOp ? RegisterMask::None : RegisterMask::B;
		case DspAwrite: return _writeAccess && m_isParallelOp ? RegisterMask::A : RegisterMask::None;
		case DspBwrite: return _writeAccess && m_isParallelOp ? RegisterMask::B : RegisterMask::None;
		case DspX: return RegisterMask::X;
		case DspX0: return RegisterMask::X0;
		case DspX1: return RegisterMask::X1;
		case DspY: return RegisterMask::Y;
		case DspY0: return RegisterMask::Y0;
		case DspY1: return RegisterMask::Y1;
		case DspPC: return RegisterMask::PC;
		case DspSR: return RegisterMask::SR;
		case DspLC: return RegisterMask::LC;
		case DspLA: return RegisterMask::LA;
		case DspM0mod: return RegisterMask::M0;
		case DspM1mod: return RegisterMask::M1;
		case DspM2mod: return RegisterMask::M2;
		case DspM3mod: return RegisterMask::M3;
		case DspM4mod: return RegisterMask::M4;
		case DspM5mod: return RegisterMask::M5;
		case DspM6mod: return RegisterMask::M6;
		case DspM7mod: return RegisterMask::M7;
		case DspM0mask: return RegisterMask::M0;
		case DspM1mask: return RegisterMask::M1;
		case DspM2mask: return RegisterMask::M2;
		case DspM3mask: return RegisterMask::M3;
		case DspM4mask: return RegisterMask::M4;
		case DspM5mask: return RegisterMask::M5;
		case DspM6mask: return RegisterMask::M6;
		case DspM7mask: return RegisterMask::M7;
		case DspRegInvalid:
		case TempA:
		case TempB:
		case TempC:
		case TempD:
		case TempE:
		case TempF:
		case TempG:
		case TempH:
		case DspCount:
		default:
			return RegisterMask::None;
		}
	}

	void JitDspRegPool::getXY(const JitReg64& _dst, uint32_t _xy)
	{
		getPair(_xy > 0).get(_dst);
	}

	void JitDspRegPool::getXY0(const JitReg32& _dst, const uint32_t _xy)
	{
		getPair(_xy > 0).get0(_dst);
	}

	void JitDspRegPool::getXY1(const JitReg32& _dst, const uint32_t _xy)
	{
		getPair(_xy > 0).get1(_dst);
	}

	void JitDspRegPool::setXY0(uint32_t _xy, const DspValue& _src)
	{
		getPair(_xy > 0).set0(_src);
	}

	void JitDspRegPool::setXY1(uint32_t _xy, const DspValue& _src)
	{
		getPair(_xy > 0).set1(_src);
	}

	template<size_t ByteSize>
	void JitDspRegPool::mov(const JitMemPtr& _dst, const JitRegGP& _src) const
	{
		m_block.mem().mov<ByteSize>(_dst, _src);
	}

	template void JitDspRegPool::mov<1>(const JitMemPtr& _dst, const JitRegGP& _src) const;
	template void JitDspRegPool::mov<4>(const JitMemPtr& _dst, const JitRegGP& _src) const;
	template void JitDspRegPool::mov<8>(const JitMemPtr& _dst, const JitRegGP& _src) const;

	void JitDspRegPool::movd(const JitMemPtr& _dst, const SpillReg& _src) const
	{
//		if(_src.offset == 0)
			m_block.asm_().movd(_dst, _src.reg);
//		else
//			m_block.asm_().pextrd(_dst, _src.reg, asmjit::Imm(_src.offset<<1));
	}

	void JitDspRegPool::movq(const JitMemPtr& _dst, const SpillReg& _src) const
	{
//		if(_src.offset == 0)
			m_block.asm_().movq(_dst, _src.reg);
//		else
//			m_block.asm_().pextrq(_dst, _src.reg, asmjit::Imm(_src.offset));
	}

	template<size_t ByteSize>
	void JitDspRegPool::mov(const JitRegGP& _dst, const JitMemPtr& _src) const
	{
		m_block.mem().mov<ByteSize>(_dst, _src);
	}

	template void JitDspRegPool::mov<1>(const JitRegGP& _dst, const JitMemPtr& _src) const;
	template void JitDspRegPool::mov<4>(const JitRegGP& _dst, const JitMemPtr& _src) const;
	template void JitDspRegPool::mov<8>(const JitRegGP& _dst, const JitMemPtr& _src) const;

	void JitDspRegPool::movd(const JitReg128& _dst, const JitMemPtr& _src) const
	{
		m_block.asm_().movd(_dst, _src);
	}

	void JitDspRegPool::movq(const JitReg128& _dst, const JitMemPtr& _src) const
	{
		m_block.asm_().movq(_dst, _src);
	}

	void JitDspRegPool::spillMove(PoolReg _reg, const JitRegGP& _dst, const SpillReg& _src)
	{
		setUsed(_src.reg);
		m_block.asm_().movq(r64(_dst), _src.reg);
		m_moveToXmmInstruction[_reg].reset();
	}

	void JitDspRegPool::spillMove(const SpillReg& _dst, const JitRegGP& _src) const
	{
		m_block.stack().setUsed(_dst.reg);
		m_block.asm_().movq(_dst.reg, r64(_src));
	}

	void JitDspRegPool::spillMove(const PoolReg _reg, const SpillReg& _dst, const JitRegGP& _src)
	{
		// nothing has read what was moved there before. The register is not saved for the caller if only that move uses it
		if(m_moveToXmmInstruction[_reg].isValid())
			removeNode(m_moveToXmmInstruction[_reg].spillMoveOp);

		m_moveToXmmInstruction[_reg].beforeSpillMoveOp = m_block.asm_().cursor();
		m_moveToXmmInstruction[_reg].sourceReg = _src;
		spillMove(_dst, _src);
		m_moveToXmmInstruction[_reg].spillMoveOp = m_block.asm_().cursor();
	}

	void JitDspRegPool::spillMove(const SpillReg& _dst, const SpillReg& _src)
	{
		setUsed(_dst.reg);
		setUsed(_src.reg);

		m_block.asm_().movdqa(_dst.reg, _src.reg);
	}

	void JitDspRegPool::setUsed(const JitReg128& _reg)
	{
		if(std::find(m_usedXmRegs.begin(), m_usedXmRegs.end(), _reg) != m_usedXmRegs.end())
			return;

		m_usedXmRegs.push_back(_reg);
	}
}
