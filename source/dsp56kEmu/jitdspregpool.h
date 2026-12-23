#pragma once

#include <array>
#include <list>
#include <vector>

#include "jitdspregpoolregpair.h"
#include "types.h"

#include "jithelper.h"
#include "opcodeanalysis.h"

namespace asmjit
{
	inline namespace ASMJIT_ABI_NAMESPACE
	{
		class BaseNode;
	}
}

namespace dsp56k
{
	// Phase 1 of the left-aligned ALU work (see LEFT_ALIGNED_ALU.md). When enabled, ALU registers held in
	// JIT host registers store the 56-bit value in bits 63..8, with bits 7..0 always zero. The DspRegs
	// memory format stays right-aligned, so the interpreter remains an independent oracle; conversion
	// happens here at the pool's load/store choke point.
	static constexpr bool g_leftAlignedAlu = true;

	// every accumulator bit position moves up by 8 when the ALU is stored left-aligned
	static constexpr uint32_t g_aluBitOffset = g_leftAlignedAlu ? 8 : 0;

	// A multiplier product needs one shift for the fractional multiply plus the left-alignment offset
	// before it can meet the accumulator.
	static constexpr uint32_t g_mpyProductShift = 1 + g_aluBitOffset;

	// x64 gets that scale for free by folding it into the operand's sign extension, which already ends
	// in a shift (see signextend24to64). aarch64 folds it into the accumulate instead - `add d, d, s,
	// lsl #n` is one instruction either way - so there it must stay out of the operand.
#ifdef HAVE_ARM64
	static constexpr uint32_t g_mpyOperandShift = 0;
#else
	static constexpr uint32_t g_mpyOperandShift = g_mpyProductShift;
#endif

	class DspValue;
	class JitBlock;

	class JitDspRegPool
	{
	public:
		friend class JitRegPoolRegPair;

		struct SpillReg
		{
			JitReg128 reg;
			uint32_t offset = 0;

			void reset()
			{
				reg.reset();
				offset = 0;
			}
			bool isValid() const
			{
				return reg.isValid();
			}
			bool equals(const SpillReg& _r) const
			{
				return offset == _r.offset && reg.equals(_r.reg);
			}
		};

		JitDspRegPool(JitBlock& _block);
		~JitDspRegPool();

		JitRegGP get(PoolReg _reg, bool _read, bool _write)
		{
			return get(JitRegGP(), _reg, _read, _write);
		}
		JitRegGP get(const JitRegGP& _dst, PoolReg _reg, bool _read, bool _write);

		DspValue read(PoolReg _src) const;
		void read(const JitRegGP& _dst, PoolReg _src);
		void write(PoolReg _dst, const DspValue& _src);

		void lock(PoolReg _reg);
		void unlock(PoolReg _reg);

		std::vector<PoolReg> lock(RegisterMask _read, RegisterMask _write);
		void unlock(const std::vector<PoolReg>& _regs);

		void releaseNonLocked();
		void releaseAll();
		void releaseWritten();
		void releaseLoaded();
		void releaseByFlags(DspRegFlags _flags);

		void discard(PoolReg _reg);

		// Where every DSP register is at one point of a block, to enter the same code again with its registers loaded
		struct State
		{
			std::array<JitRegGP, DspCount> gps;
			std::array<SpillReg, DspCount> xmms;
			DspRegFlags written = DspRegFlags::None;

			bool isUsed(const size_t _reg) const { return gps[_reg].isValid() || xmms[_reg].isValid(); }
		};

		// What is in registers now has to be there at run time from here on. Returns false if the pool is in a state that
		// cannot be entered from elsewhere
		bool getState(State& _state);
		// true if a register that is in use was loaded or moved by code that a branch may have skipped
		bool isLoadedConditionally() const;
		static bool holdSameRegs(const State& _a, const State& _b);
		// moves every register from where it is in _from to where it is in _to, returns the number of moves
		size_t moveRegs(const State& _from, const State& _to, bool _countOnly = false) const;

		JitBlock& getBlock() { return m_block; }

		void debugStoreAll();

		bool hasWrittenRegs() const { return m_writtenDspRegs != DspRegFlags::None; }

		DspRegFlags getLoadedRegs() const { return m_loadedDspRegs; }
		DspRegFlags getWrittenRegs() const { return m_writtenDspRegs; }
		DspRegFlags getSpilledRegs() const { return m_spilledDspRegs; }

		void setRepMode(bool _repMode) { m_repMode = _repMode; }

		bool isInUse(const JitReg128& _xmm) const;
		bool isInUse(const JitRegGP& _gp) const;
		bool isInUse(PoolReg _reg) const;

		PoolReg aquireTemp();
		void releaseTemp(PoolReg _reg);

		bool isWritten(PoolReg _reg) const		{ return flagTest(m_writtenDspRegs, _reg); }

		// drops a pending write-back without emitting the store. Only valid if the value is provably dead in memory
		void discardWritten(const PoolReg _reg)	{ clearWritten(_reg); }
		bool isLocked(PoolReg _reg) const		{ return flagTest(m_lockedGps, _reg); }

		bool move(PoolReg _dst, PoolReg _src);
		bool move(const JitRegGP& _dst, PoolReg _src);

		void setIsParallelOp(bool _isParallelOp, RegisterMask _moveRegs = RegisterMask::AB);

		// A parallel op only needs the separate DspAwrite latch for an accumulator the parallel
		// MOVE actually touches - that latch exists so the move's write wins over the ALU's
		// write-back (see UnitTests::max_parallel). When the move does not name this accumulator
		// at all, the ALU can work in place and skip both the extra register and the copy that
		// seeds it. Gated on read OR write: the latch's exact role for a reading move is not
		// something the tests pin down, so this stays on the conservative side.
		bool aluNeedsWriteReg(const TWord _alu) const
		{
			return m_isParallelOp && any(m_parallelMoveRegs, _alu ? RegisterMask::B : RegisterMask::A);
		}

		bool isParallelOp() const
		{
			return m_isParallelOp;
		}

		void parallelOpEpilog();

		void resetDirty()
		{
			m_dirty = false;
		}

		bool isDirty() const
		{
			return m_dirty;
		}

		void movDspReg(const TReg5& _dst, const DspValue& _src) const;
		void movDspReg(DspValue& _dst, const TReg5& _src) const;

		void movDspReg(const TReg24& _dst, const DspValue& _src) const;
		void movDspReg(DspValue& _dst, const TReg24& _src) const;

		template<typename T, unsigned int B>
		void movDspReg(const RegType<T, B>& _reg, const JitRegGP& _src) const
		{
			static_assert(sizeof(_reg.var) == sizeof(uint64_t) || sizeof(_reg.var) == sizeof(uint32_t) || sizeof(_reg.var) == sizeof(uint8_t), "unknown register size");

			mov<sizeof(_reg.var)>(makeDspPtr(_reg), _src);
		}

		template<typename T, unsigned int B>
		void movDspReg(const RegType<T, B>& _reg, const SpillReg& _src) const
		{
			if constexpr (sizeof(_reg.var) == sizeof(uint32_t))
				movd(makeDspPtr(_reg), _src);
			else if constexpr (sizeof(_reg.var) == sizeof(uint64_t))
				movq(makeDspPtr(_reg), _src);
			static_assert(sizeof(_reg.var) == sizeof(uint64_t) || sizeof(_reg.var) == sizeof(uint32_t), "unknown register size");
		}

		void movDspReg(const TWord& _reg, const SpillReg& _src) const
		{
			movd(makeDspPtr(&_reg, sizeof(_reg)), _src);
		}

		void movDspReg(const TWord& _reg, const JitRegGP& _src) const
		{
			mov<sizeof(_reg)>(makeDspPtr(&_reg, sizeof(_reg)), r32(_src));
		}

		void movDspReg(const int8_t& _dst, const JitRegGP& _src) const;

		template<typename T, unsigned int B>
		void movDspReg(const JitRegGP& _dst, const RegType<T, B>& _reg) const
		{
			static_assert(sizeof(_reg.var) == sizeof(uint64_t) || sizeof(_reg.var) == sizeof(uint32_t) || sizeof(_reg.var) == sizeof(uint8_t), "unknown register size");
			mov<sizeof(_reg.var)>(_dst, makeDspPtr(_reg));
		}

		void movDspReg(const JitRegGP& _dst, const TWord& _reg) const
		{
			mov<sizeof(_reg)>(r32(_dst), makeDspPtr(&_reg, sizeof(_reg)));
		}

		void movDspReg(const JitRegGP& _dst, const int8_t& _src) const;

		template<typename T, unsigned int B>
		JitMemPtr makeDspPtr(const RegType<T, B>& _reg) const
		{
			return makeDspPtr(&_reg, sizeof(_reg.var));
		}

		JitMemPtr makeDspPtr(const void* _ptr, size_t _size) const;

		void reset();

		RegisterMask toRegisterMask(PoolReg _reg, bool _writeAccess);

		void getXY(const JitReg64& _dst, uint32_t _xy);
		void getXY0(const JitReg32& _dst, uint32_t _xy);
		void getXY1(const JitReg32& _dst, uint32_t _xy);

		void setXY0(uint32_t _xy, const DspValue& _src);
		void setXY1(uint32_t _xy, const DspValue& _src);

		const auto& gpList() const { return m_gpList; }
		const auto& xmmList() const { return m_xmList; }

		bool canMakeSpace(PoolReg _reg, PoolReg _excludeReg) const;
		bool canMakeSpace(PoolReg _excludeReg = PoolReg::DspCount) const;

	private:
		JitRegPoolRegPair& getPair(const bool _y)
		{
			return _y ? m_pairY : m_pairX;
		}
		void parallelOpEpilog(PoolReg _aluReadReg, PoolReg _aluWriteReg);
		
		void makeSpace(PoolReg _wantedReg);
		void clear();

		void load(const JitRegGP& _dst, PoolReg _src);
		void store(PoolReg _dst, const JitRegGP& _src) const;
		void store(PoolReg _dst, const SpillReg& _src);

		bool release(PoolReg _dst);

		template<typename T> void push(std::list<T>& _dst, const T& _src)
		{
			if(m_repMode)
				_dst.push_front(_src);
			else
				_dst.push_back(_src);
		}

		void setLoaded(PoolReg _reg)				{ flagSet(m_loadedDspRegs, _reg); }
		void clearLoaded(PoolReg _reg)			{ flagClear(m_loadedDspRegs, _reg); }

		void setWritten(PoolReg _reg)			{ m_dirty |= flagSet(m_writtenDspRegs, _reg); }
		void clearWritten(PoolReg _reg)			{ m_dirty |= flagClear(m_writtenDspRegs, _reg); }

		void setLocked(PoolReg _reg)				{ flagSet(m_lockedGps, _reg); }
		void clearLocked(PoolReg _reg)			{ flagClear(m_lockedGps, _reg); }

		void setSpilled(PoolReg _reg)			{ flagSet(m_spilledDspRegs, _reg); }
		void clearSpilled(PoolReg _reg)			{ flagClear(m_spilledDspRegs, _reg); }

		static bool flagSet(DspRegFlags& _flags, PoolReg _reg);
		static bool flagClear(DspRegFlags& _flags, PoolReg _reg);
		static bool flagTest(const DspRegFlags& _flags, PoolReg _reg);

		template<typename T> class RegisterList
		{
		public:
			RegisterList()
			{
				m_used.reserve(DspCount);
				m_available.reserve(DspCount);
			}

			bool isFull() const					{ return m_available.empty(); }
			bool isUsed(PoolReg _reg) const		{ return m_usedMap[_reg].isValid(); }
			bool isUsed(const T& _reg) const
			{
				for(size_t i=0; i<DspCount; ++i)
				{
					if(m_usedMap[i].equals(_reg))
						return true;
				}
				return false;
			}
			bool empty() const					{ return m_used.empty(); }
			size_t available() const			{ return m_available.size(); }
			size_t size() const { return m_used.size(); }

			bool acquire(T& _dst, const PoolReg _reg, bool _pushFront)
			{
				const auto existing = m_usedMap[_reg];

				if(existing.isValid())
				{
					if(!_pushFront)
					{
						remove(m_used, _reg);
						m_used.push_back(_reg);
					}
					_dst = existing;
					return true;
				}

				if(isFull())
					return false;

				auto res = m_available.front();
				m_available.erase(m_available.begin());
				m_usedMap[_reg] = res;

				push(m_used, _reg, _pushFront);
				_dst = res;
				return true;
			}

			bool get(T& _dst, const PoolReg _reg)
			{
				_dst = m_usedMap[_reg];
				return _dst.isValid();
			}

			bool release(T& _dst, PoolReg _reg, bool _pushFront)
			{
				_dst = m_usedMap[_reg];
				if(!_dst.isValid())
					return false;
				push(m_available, _dst, _pushFront);
				remove(m_used, _reg);
				m_usedMap[_reg].reset();
				return true;
			}

			void addHostReg(const T& _hr)
			{
				m_available.push_back(_hr);
			}

			void clear()
			{
				m_available.clear();
				m_used.clear();
				for(size_t i=0; i<DspCount; ++i)
					m_usedMap[i].reset();
			}

			const std::vector<PoolReg>& used() const { return m_used; }

		private:
			template<typename TT> static void push(std::vector<TT>& _dst, const TT& _src, bool _pushFront)
			{
				if(_pushFront)
					_dst.insert(_dst.begin(), _src);
				else
					_dst.push_back(_src);
			}
			template<typename TT> static void remove(std::vector<TT>& _dst, const PoolReg _src)
			{
				for(auto it = _dst.begin(); it != _dst.end(); ++it)
				{
					if(*it == _src)
					{
						_dst.erase(it);
						break;
					}
				}
			}
			std::vector<T> m_available;
			std::vector<PoolReg> m_used;
			T m_usedMap[DspCount];
		};

		template<size_t ByteSize>
		void mov (const JitMemPtr& _dst, const JitRegGP& _src) const;
		void movd(const JitMemPtr& _dst, const SpillReg& _src) const;
		void movq(const JitMemPtr& _dst, const SpillReg& _src) const;

		template<size_t ByteSize>
		void mov (const JitRegGP& _dst , const JitMemPtr& _src) const;
		void movd(const JitReg128& _dst, const JitMemPtr& _src) const;
		void movq(const JitReg128& _dst, const JitMemPtr& _src) const;

		void spillMove(PoolReg _reg, const JitRegGP& _dst, const SpillReg& _src);
		void spillMove(const SpillReg& _dst, const JitRegGP& _src) const;
		void spillMove(PoolReg _reg, const SpillReg& _dst, const JitRegGP& _src);
		void spillMove(const SpillReg& _dst, const SpillReg& _src);

		void setUsed(const JitReg128& _reg);

		JitBlock& m_block;

		DspRegFlags m_lockedGps = DspRegFlags::None;
		DspRegFlags m_writtenDspRegs = DspRegFlags::None;
		DspRegFlags m_loadedDspRegs = DspRegFlags::None;
		DspRegFlags m_spilledDspRegs = DspRegFlags::None;

		RegisterList<JitRegGP> m_gpList;
		RegisterList<SpillReg> m_xmList;

		struct SpillMove
		{
			asmjit::BaseNode* beforeSpillMoveOp = nullptr;
			asmjit::BaseNode* spillMoveOp = nullptr;
			JitRegGP sourceReg{};

			bool isValid() const { return spillMoveOp != nullptr; }

			void reset()
			{
				beforeSpillMoveOp = spillMoveOp = nullptr;
				sourceReg.reset();
			}
		};

		std::array<SpillMove, DspCount> m_moveToXmmInstruction{};
		std::array<asmjit::BaseNode*, DspCount> m_beforeLastMove{};	// where the last load or move of a register was emitted

		void removeNode(asmjit::BaseNode* _node);

		std::vector<PoolReg> m_availableTemps;
		std::list<JitReg128> m_usedXmRegs;
		size_t m_spillXmmCount = 0;

		bool m_isParallelOp = false;
		RegisterMask m_parallelMoveRegs = RegisterMask::AB;
		bool m_repMode = false;
		bool m_dirty = false;

		JitRegPoolRegPair m_pairX, m_pairY;
	};
}
