#include "jittypes.h"

#ifdef HAVE_ARM64

#include "opcodecycles.h"
#include "dsp.h"
#include "jitblockruntimedata.h"
#include "jitdspmode.h"
#include "jitops.h"
#include "jitops_mem.inl"
#include "asmjit/core/operand.h"

// Unfortunaly headers for Windows ARM define mvn as an unscoped macro, we need to get rid of it as its an aarch64 instruction and we use it via asmjit
#undef mvn

namespace dsp56k
{
	void JitOps::XY0to56(const JitReg64& _dst, int _xy) const
	{
		getBlock().dspRegPool().getXY0(r32(_dst), _xy);
		if(m_block.getMode() && m_block.getMode()->testSR(SRB_SA))
		{
			m_asm.lsr(r32(_dst), r32(_dst), asmjit::Imm(8));
			m_asm.sbfiz(_dst, _dst, asmjit::Imm(40), asmjit::Imm(16));
		}
		else
			m_asm.sbfiz(_dst, _dst, asmjit::Imm(32), asmjit::Imm(24));
		if constexpr (!g_leftAlignedAlu)
			m_asm.lsr(_dst, _dst, asmjit::Imm(8));
	}

	void JitOps::XY1to56(const JitReg64& _dst, int _xy) const
	{
		getBlock().dspRegPool().getXY1(r32(_dst), _xy);
		if(m_block.getMode() && m_block.getMode()->testSR(SRB_SA))
		{
			m_asm.lsr(r32(_dst), r32(_dst), asmjit::Imm(8));
			m_asm.sbfiz(_dst, _dst, asmjit::Imm(40), asmjit::Imm(16));
		}
		else
			m_asm.sbfiz(_dst, _dst, asmjit::Imm(32), asmjit::Imm(24));
		if constexpr (!g_leftAlignedAlu)
			m_asm.lsr(_dst, _dst, asmjit::Imm(8));
	}

	void JitOps::alu_abs(const JitRegGP& _r)
	{
		m_asm.cmp(_r, asmjit::Imm(0));
		m_asm.cneg(_r, _r, asmjit::arm::CondCode::kLT);			// negate if < 0
	}
	
	void JitOps::alu_and(const TWord ab, DspValue& _v)
	{
		m_asm.shl(r64(_v), asmjit::Imm(24 + g_aluBitOffset));

		AluRef alu(m_block, ab);

		{
			const RegGP r(m_block);
			m_asm.ands(r, alu.get(), r64(_v));
			ccr_update_ifZero(CCRB_Z);

			m_asm.lsr(r, r, asmjit::Imm(24 + g_aluBitOffset));
			m_asm.bfi(alu, r, asmjit::Imm(24 + g_aluBitOffset), asmjit::Imm(24));
		}

		_v.release();

		// S L E U N Z V C
		// v - - - * * * -
		ccr_n_update_by47(alu);
		ccr_clear(CCR_V);
	}

	void JitOps::alu_asl(const TWord _abSrc, const TWord _abDst, const ShiftReg* _v, TWord _immediate/* = 0*/, const bool _updateCarry/* = true*/)
	{
		AluRef alu(m_block, _abDst, _abDst == _abSrc, true);
		if (_abDst != _abSrc)
			m_dspRegs.getALU(alu.get(), _abSrc);

		aluSignextendTo64(alu);

		const RegGP oldAlu(m_block);
		m_asm.mov(oldAlu, alu);

		if(_v)
			m_asm.lsl(alu, alu, _v->get());
		else
			m_asm.lsl(alu, alu, asmjit::Imm(_immediate));

		// C is the last bit shifted out of the accumulator. Reading it back out of the SHIFTED value at
		// a fixed bit only works while the accumulator sits in bits 55..0 - left-aligned its bit 55 is
		// at register bit 63, so a left shift pushes it out of the register altogether and bit 56 is a
		// different bit entirely. Take it from the value BEFORE the shift instead: shifting left by n,
		// the last bit to leave is bit (56 + g_aluBitOffset - n). x64 gets this for free from the host
		// carry, which is why only this back end was wrong.
		if(_updateCarry)
		{
			constexpr auto msb = 56 + g_aluBitOffset;

			// A shift of zero shifts nothing out, so C is cleared - the interpreter spells this out as
			// (_shiftAmount && bittest(...)). It has to be handled explicitly here because bit msb-0 is
			// bit 64, which does not exist, and a variable shift by 64 is masked back to 0 by the
			// hardware and would read the wrong bit instead.
			if(_v)
			{
				const RegGP c(m_block);
				m_asm.mov(r32(c), asmjit::Imm(msb));
				m_asm.sub(r32(c), r32(c), r32(_v->get()));
				m_asm.lsr(r64(c), r64(oldAlu), r64(c));
				m_asm.cmp(r32(_v->get()), asmjit::Imm(0));
				m_asm.csel(r64(c), asmjit::a64::regs::xzr, r64(c), asmjit::arm::CondCode::kZero);
				copyBitToCCR(r64(c), 0, CCRB_C);
			}
			else if(_immediate)
			{
				copyBitToCCR(oldAlu, msb - _immediate, CCRB_C);
			}
			else
			{
				ccr_clear(CCR_C);
			}
		}

		// Overflow: Set if Bit 55 is changed any time during the shift operation, cleared otherwise.
		// The easiest way to check this is to shift back and compare if the initial alu value is identical ot the backshifted one
		{
			const RegScratch s(m_block);
			if(_v || !g_leftAlignedAlu)
			{
				aluSignextendTo64(s, alu);
				if(_v)
					m_asm.asr(s, s, _v->get());
				else
					m_asm.asr(s, s, asmjit::Imm(_immediate));
				m_asm.cmp(s, oldAlu.get());
			}
			else
			{
				m_asm.cmp(oldAlu.get(), alu.get(), asmjit::arm::asr(_immediate));
			}
			m_asm.cset(s, asmjit::arm::CondCode::kNotZero);
			ccr_vl_update(s);
		}

		// left-aligned, the bits below the accumulator are zero before and after a shift to the left
		if constexpr (!g_leftAlignedAlu)
			m_dspRegs.mask56(alu);

		ccr_dirty(_abDst, alu, static_cast<CCRMask>(CCR_E | CCR_N | CCR_U | CCR_Z));
	}
	
	void JitOps::alu_asr(const TWord _abSrc, const TWord _abDst, const ShiftReg* _v, TWord _immediate/* = 0*/, const bool _updateCarry/* = true*/)
	{
		AluRef alu(m_block, _abDst, _abDst == _abSrc, true);
		if (_abDst != _abSrc)
			m_dspRegs.getALU(alu.get(), _abSrc);

		const CcrBatchUpdate bu(*this, _updateCarry ? static_cast<CCRMask>(CCR_C | CCR_V) : CCR_V);

		aluExtendTo64(alu);						// make sign-extend possible in our wide registers
		if(_v)
			m_asm.asr(alu, alu, _v->get());
		else
			m_asm.asr(alu, alu, asmjit::Imm(_immediate));

		if(_updateCarry)
			copyBitToCCR(alu, 7, CCRB_C);			// carry is the last bit shifted out, we can grab it at bit pos 7 now as we pre-shifted left by 8

		aluRestoreFrom64(alu);					// discards bits below the accumulator - the hardware has no resolution there

//		ccr_clear(CCR_V);						// cleared by batch update

		ccr_dirty(_abDst, alu, static_cast<CCRMask>(CCR_E | CCR_N | CCR_U | CCR_Z));
	}

	void JitOps::alu_bclr(const DspValue& _dst, const TWord _bit)
	{
		copyBitToCCR(_dst.get(), _bit, CCRB_C);
		m_asm.and_(_dst.get(), _dst.get(), asmjit::Imm(~(1ull << _bit)));
	}

	void JitOps::alu_bset(const DspValue& _dst, const TWord _bit)
	{
		copyBitToCCR(_dst.get(), _bit, CCRB_C);
		m_asm.orr(_dst.get(), _dst.get(), asmjit::Imm(1ull << _bit));
	}

	void JitOps::alu_bchg(const DspValue& _dst, const TWord _bit)
	{
		copyBitToCCR(_dst.get(), _bit, CCRB_C);
		m_asm.eor(_dst.get(), _dst.get(), asmjit::Imm(1ull << _bit));
	}

	void JitOps::alu_lsl(TWord ab, const DspValue& _shiftAmount)
	{
		DspValue d(m_block);
		getALU1(d, ab);

		if(_shiftAmount.isImm24())
			m_asm.lsl(r32(d), r32(d), asmjit::Imm(_shiftAmount.imm24()));
		else
			m_asm.lsl(r32(d), r32(d), _shiftAmount.get());

		copyBitToCCR(r32(d), 24, CCRB_C);

		m_asm.ands(r32(d), r32(d), asmjit::Imm(0xffffff));
		ccr_update_ifZero(CCRB_Z);

		copyBitToCCR(r32(d.get()), 23, CCRB_N);
		ccr_clear(CCR_V);

		setALU1(ab, d);
	}

	void JitOps::alu_lsr(TWord ab, const DspValue& _shiftAmount)
	{
		DspValue d(m_block);
		getALU1(d, ab);

		if(_shiftAmount.isImm24() && _shiftAmount.imm24() && _shiftAmount.imm24() < 32)
		{
			// C is the last bit that is shifted out. The result is positive and V is cleared: write C, V, Z and N at once
			const RegGP c(m_block);
			const RegScratch z(m_block);

			m_asm.ubfx(r32(c), r32(d), asmjit::Imm(_shiftAmount.imm24() - 1), asmjit::Imm(1));
			m_asm.lsr(r32(d), r32(d), asmjit::Imm(_shiftAmount.imm24()));
			m_asm.cmp(r32(d), asmjit::Imm(0));
			m_asm.cset(r32(z), asmjit::arm::CondCode::kZero);
			m_asm.orr(r32(c), r32(c), r32(z), asmjit::arm::lsl(CCRB_Z));

			static_assert(CCRB_C == 0 && CCRB_V == 1 && CCRB_Z == 2 && CCRB_N == 3);
			ccr_clearDirty(static_cast<CCRMask>(CCR_C | CCR_V | CCR_Z | CCR_N));
			m_asm.bfi(r32(m_dspRegs.getSR(JitDspRegs::ReadWrite)), r32(c), asmjit::Imm(CCRB_C), asmjit::Imm(4));

			setALU1(ab, d);
			return;
		}

		m_asm.lsl(r32(d), r32(d), asmjit::Imm(1));		// we need to preseve the carry bit to be able to copy it
		if(_shiftAmount.isImm24())
			m_asm.lsr(r32(d), r32(d), asmjit::Imm(_shiftAmount.imm24()));
		else
			m_asm.lsr(r32(d), r32(d), _shiftAmount.get());

		copyBitToCCR(r32(d), 0, CCRB_C);
		m_asm.lsr(r32(d), r32(d), asmjit::Imm(1));

		m_asm.test_(r32(d.get()));
		ccr_update_ifZero(CCRB_Z);
		copyBitToCCR(r32(d), 23, CCRB_N);

		ccr_clear(CCR_V);
		setALU1(ab, d);
	}

	uint64_t JitOps::getRounder(const JitDspMode& _mode)
	{
		uint64_t r = 0x800000ull << g_aluBitOffset;

		if(_mode.testSR(SRB_S1))	r >>= 1;
		if(_mode.testSR(SRB_S0))	r <<= 1;

		return r;
	}

	void JitOps::alu_rnd(TWord ab, const JitReg64& d, const bool _needsSignextend/* = true*/, const bool _rounderAdded/* = false*/)
	{
		if(_needsSignextend)
			aluSignextendTo64(d);

		RegGP rounder(m_block);

		const JitDspMode* mode = m_block.getMode();

		if(mode)
		{
			const auto r = getRounder(*mode);

			// the same as below, with masks that fit into the instructions
			const auto mask = (r << 1) - 1;

			if(!_rounderAdded)
			{
				m_asm.mov(rounder, asmjit::Imm(r));
				m_asm.add(d, rounder.get());
			}

			if(mode->testSR(SRB_RM))
			{
				m_asm.and_(d, d, asmjit::Imm(~mask));
			}
			else
			{
				// both results at once, then select
				m_asm.and_(rounder, d, asmjit::Imm(~((r << 1) | mask)));
				m_asm.tst(d, asmjit::Imm(mask));
				m_asm.and_(d, d, asmjit::Imm(~mask));
				m_asm.csel(d, rounder.get(), d, asmjit::arm::CondCode::kZero);
			}

			ccr_dirty(ab, d, static_cast<CCRMask>(CCR_E | CCR_N | CCR_U | CCR_Z | CCR_V));
			return;
		}
		{
			m_asm.mov(rounder, asmjit::Imm(0x800000ull << g_aluBitOffset));

			const ShiftReg shifter(m_block);
			m_asm.mov(shifter, asmjit::a64::xzr);
			sr_getBitValue(shifter, SRB_S1);
			m_asm.shr(rounder, shifter.get());
			sr_getBitValue(shifter, SRB_S0);
			m_asm.shl(rounder, shifter.get());
		}

		m_asm.add(d, rounder.get());

		m_asm.shl(rounder, asmjit::Imm(1));

		{
			// mask = all the bits to the right of, and including the rounding position
			const RegGP mask(m_block);
			m_asm.sub(mask, rounder, asmjit::Imm(1));

			auto noSM = [&]()
			{
				// convergent rounding. If all mask bits are cleared

				// then the bit to the left of the rounding position is cleared in the result
				// if (!(_alu.var & mask)) 
				//	_alu.var&=~(rounder<<1);

				{
					const RegScratch aluIfAndWithMaskIsZero(m_block);
					m_asm.bic(aluIfAndWithMaskIsZero, d, rounder.get());
					m_asm.tst(d, mask.get());
					m_asm.csel(d, aluIfAndWithMaskIsZero.get(), d, asmjit::arm::CondCode::kZero);
				}
			};

			const auto skipNoScalingMode = m_asm.newLabel();

			// if (!sr_test_noCache(SR_RM))
			m_asm.tbnz(m_dspRegs.getSR(JitDspRegs::Read), asmjit::Imm(SRB_RM), skipNoScalingMode);
			noSM();
			m_asm.bind(skipNoScalingMode);

			// all bits to the right of and including the rounding position are cleared.
			// _alu.var&=~mask;
			m_asm.bic(d, d, mask.get());
		}

		ccr_dirty(ab, d, static_cast<CCRMask>(CCR_E | CCR_N | CCR_U | CCR_Z | CCR_V));
		m_dspRegs.mask56(d);
	}


	void JitOps::alu_insert(TWord ab, const DspValue& _src, DspValue& _widthOffset)
	{
		AluRef d(m_block, ab);

		const ShiftReg width(m_block);
		const RegGP offset(m_block);
		decodeBitfieldControl(_widthOffset, width.get(), offset.get());
		_widthOffset.release();

		// const auto mask = (1<<width) - 1;
		const RegGP mask(m_block);
		m_asm.mov(r32(mask), asmjit::Imm(1));
		m_asm.shl(mask, width.get());
		m_asm.dec(mask);

		// const uint64_t offset = widthOffset & 0x3f;
		// the offset is relative to the 56-bit value; shifting both the value and the mask by the
		// aligned offset places the field correctly in either representation
		if constexpr (g_leftAlignedAlu)
			m_asm.add(offset.get(), asmjit::Imm(g_aluBitOffset));

		// uint64_t s = src & mask;
		const RegGP s(m_block);
		m_asm.mov(r32(s), r32(_src.get()));
		m_asm.and_(r32(s), r32(mask));

		// s <<= offset;
		m_asm.shl(s.get(), offset.get());

		// d &= ~(static_cast<uint64_t>(mask) << offset);
		m_asm.shl(r64(mask), offset.get());
		m_asm.bic(d.get(), d.get(), mask);

		// d |= s;
		m_asm.or_(d, s);

		ccr_clear(CCR_C);
		ccr_clear(CCR_V);
		ccr_dirty(ab, d, static_cast<CCRMask>(CCR_E | CCR_U | CCR_N | CCR_Z));
	}

	void JitOps::op_Btst_ea(TWord op)
	{
		btstSerialStatusSpinloop<Btst_ea>(op);

		DspValue r(m_block);
		readMem<Btst_ea>(r, op);
		copyBitToCCR(r.get(), getBit<Btst_ea>(op), CCRB_C);
	}

	void JitOps::op_Btst_aa(TWord op)
	{
		DspValue r(m_block);
		readMem<Btst_aa>(r, op);
		copyBitToCCR(r.get(), getBit<Btst_aa>(op), CCRB_C);
	}

	void JitOps::op_Btst_pp(TWord op)
	{
		DspValue r(m_block);
		readMem<Btst_pp>(r, op);
		copyBitToCCR(r.get(), getBit<Btst_pp>(op), CCRB_C);
	}

	void JitOps::op_Btst_qq(TWord op)
	{
		btstSerialStatusSpinloop<Btst_qq>(op);

		DspValue r(m_block);
		readMem<Btst_qq>(r, op);
		copyBitToCCR(r.get(), getBit<Btst_qq>(op), CCRB_C);
	}

	void JitOps::op_Btst_D(TWord op)
	{
		const auto dddddd = getFieldValue<Btst_D, Field_DDDDDD>(op);
		const auto bit = getBit<Btst_D>(op);

		DspValue r(m_block);
		decode_dddddd_read(r, dddddd);

		copyBitToCCR(r.get(), bit, CCRB_C);
	}

	void JitOps::op_Clb(TWord op)
	{
		const auto S = getFieldValue(Clb, Field_S, op);
		const auto D = getFieldValue(Clb, Field_D, op);

		AluRef s(m_block, S, true, D == S);
		AluRef d(m_block, D, S == D, true);

		const RegGP t(m_block);
		const RegGP shifted(m_block);
		if constexpr (g_leftAlignedAlu)
			m_asm.mov(r64(shifted), r64(s));	// count from the MSB; left-aligned it is already there
		else
			m_asm.lsl(r64(shifted), r64(s), asmjit::Imm(8));

		// this instruction counts the number of equal bits starting at the MSB
		// We only count leading zeroes, so we invert the source if the MSB is a 1
		m_asm.bitTest(r64(shifted), 63);
		m_asm.cinv(r64(t), r64(shifted), asmjit::arm::CondCode::kNotZero);

		// prevent that we get a result that is > 56
		m_asm.or_(r64(t), asmjit::Imm(0xff));

		m_asm.clz(r64(t), r64(t));
		m_asm.neg(r32(t));
		m_asm.add(r32(t), asmjit::Imm(9));	// range of DSP result is -47 ... +8

		// special case: if the source alu is 0, the result is 0
		m_asm.test_(s);
		m_asm.csel(r32(t), r32(t), asmjit::a64::regs::wzr, asmjit::arm::CondCode::kNotZero);

		m_asm.lsl(r64(d), r64(t), asmjit::Imm(24 + g_aluBitOffset));

		// N and Z describe the count just installed. The destination need not have been loaded, and LSL does
		// not set NZCV, so take both from the result explicitly.
		CcrBatchUpdate ccrBatch(*this, CCR_N, CCR_Z, CCR_V);
		copyBitToCCR(d, 47 + g_aluBitOffset, CCRB_N);
		m_asm.test_(r64(d));
		ccr_update_ifZero(CCRB_Z);
	}

	void JitOps::op_Div(TWord op)
	{
		const auto ab = getFieldValue<Div, Field_d>(op);
		const auto jj = getFieldValue<Div, Field_JJ>(op);

		m_ccrRead |= CCR_C;
		updateDirtyCCR(CCR_C);

		AluRef d(m_block, ab);

		if (m_repMode == RepNone || m_repMode == RepLast)
		{
			// V and L updates
			// V: Set if the MSB of the destination operand is changed as a result of the instructions left shift operation.
			// L: Set if the Overflow bit (V) is set.
			// What we do is we check if bits 55 and 54 of the ALU are not identical (host parity bit cleared) and set V accordingly.
			// Nearly identical for L but L is only set, not cleared as it is sticky
			const RegGP r(m_block);
			const auto sr = m_dspRegs.getSR(JitDspRegs::ReadWrite);

			m_asm.eor(r, d, d, asmjit::arm::lsr(1));
			m_asm.ubfx(r, r, asmjit::Imm(54 + g_aluBitOffset), asmjit::Imm(1));
			m_asm.bfi(sr, r, asmjit::Imm(CCRB_V), asmjit::Imm(1));
			m_asm.lsl(r, r, asmjit::Imm(CCRB_L));
			m_asm.orr(sr, sr, r.get());

			m_ccrDirty = static_cast<CCRMask>(m_ccrDirty & ~(CCR_L | CCR_V));
		}

		{
			DspValue s(m_block);
			decode_JJ_read(s, jj);

			m_asm.shl(r64(s), asmjit::Imm(40));
			m_asm.sar(r64(s), asmjit::Imm(16 - g_aluBitOffset));	// land on the ALU field position

			const RegGP addOrSub(m_block);
			m_asm.eor(addOrSub, r64(s), d.get());

			m_asm.shl(d, asmjit::Imm(1));

			m_asm.bitTest(m_dspRegs.getSR(JitDspRegs::Read), CCRB_C);
			if constexpr (g_leftAlignedAlu)
			{
				// the carry enters at the LSB of the 56-bit value, which is bit 8 of the register
				const RegScratch c(m_block);
				m_asm.cset(r64(c.get()), asmjit::arm::CondCode::kNotZero);
				m_asm.add(d, d, r64(c.get()), asmjit::arm::lsl(g_aluBitOffset));
			}
			else
			{
				m_asm.cinc(d, d, asmjit::arm::CondCode::kNotZero);
			}

			const RegScratch dLsWord(m_block);
			m_asm.and_(dLsWord, d.get(), asmjit::Imm(g_leftAlignedAlu ? 0xffffff00 : 0xffffff));

			const asmjit::Label sub = m_asm.newLabel();
			const asmjit::Label end = m_asm.newLabel();

			m_asm.bitTest(addOrSub, 55 + g_aluBitOffset);

			m_asm.jz(sub);
			m_asm.add(d, r64(s));
			m_asm.jmp(end);

			m_asm.bind(sub);
			m_asm.sub(d, r64(s));

			m_asm.bind(end);
			m_asm.and_(d, asmjit::Imm(g_leftAlignedAlu ? 0xffffffff00000000 : 0xffffffffff000000));
			m_asm.orr(d, d, dLsWord);
		}

		// C is set if bit 55 of the result is cleared
		m_asm.bitTest(d, 55 + g_aluBitOffset);
		ccr_update_ifZero(CCRB_C);

		m_dspRegs.mask56(d);
	}

	void JitOps::op_Rep_Div(const TWord _op, const TWord _iterationCount)
	{
		m_blockRuntimeData.getEncodedInstructionCount() += _iterationCount;
		m_blockRuntimeData.getEncodedCycleCount() += (_iterationCount - 1) * dsp56k::calcCycles(Div, m_pcCurrentOp + 1, _op, m_block.dsp().memory().getBridgedMemoryAddress(), 1);

		const auto ab = getFieldValue<Div, Field_d>(_op);
		const auto jj = getFieldValue<Div, Field_JJ>(_op);

		m_ccrRead |= CCR_C;
		updateDirtyCCR(CCR_C);

		AluRef d(m_block, ab);
		const auto alu = d.get();

		auto ccrUpdateVL = [&]()
		{
			// V and L updates
			// V: Set if the MSB of the destination operand is changed as a result of the instructions left shift operation.
			// L: Set if the Overflow bit (V) is set.
			// What we do is we check if bits 55 and 54 of the ALU are not identical (host parity bit cleared) and set V accordingly.
			// Nearly identical for L but L is only set, not cleared as it is sticky
			// TODO: L is only derived from the last step here, but the DSP makes it sticky by ORing the
			// per-step V across all N steps. Reproducing that needs the per-step V accumulated inside the
			// loop, which costs instructions in the hottest block in the emulator, so it is deliberately
			// not done. It only differs for a division whose dividend is out of range, see the last case
			// of rep_div_powerOfTwo.
			const RegGP r(m_block);
			const auto sr = m_dspRegs.getSR(JitDspRegs::ReadWrite);

			m_asm.eor(r, alu, alu, asmjit::arm::lsr(1));
			m_asm.ubfx(r, r, asmjit::Imm(54 + g_aluBitOffset), asmjit::Imm(1));
			m_asm.bfi(sr, r, asmjit::Imm(CCRB_V), asmjit::Imm(1));
			m_asm.lsl(r, r, asmjit::Imm(CCRB_L));
			m_asm.orr(sr, sr, r.get());

			m_ccrDirty = static_cast<CCRMask>(m_ccrDirty & ~(CCR_L | CCR_V));
		};

		DspValue sPos(m_block, UsePooledTemp);

		decode_JJ_read(sPos, jj);

		RegGP addOrSub(m_block);
		RegGP carry(m_block);
		const RegGP s(m_block);

		// once
		m_asm.shl(r64(sPos), asmjit::Imm(40));
		m_asm.sar(r64(sPos), asmjit::Imm(16 - g_aluBitOffset));	// land on the ALU field position

		m_asm.tst(r64(sPos), r64(sPos));
		m_asm.cneg(r64(sPos), r64(sPos), asmjit::arm::CondCode::kSign);

		aluSignextendTo64(alu);

		m_asm.ubfx(carry, m_dspRegs.getSR(JitDspRegs::Read), asmjit::Imm(CCRB_C), 1);

		const auto loopIteration = [&](bool _needsTestAlu, bool _updateCCR)
		{
			if (_needsTestAlu)
				m_asm.tst(alu, alu);
			m_asm.cneg(s, r64(sPos), asmjit::arm::CondCode::kNotSign);

			// One division step is alu = alu*2 + carry + s, and each step depends on the previous one, so
			// this chain is pure latency - it is what makes the rep/div block the hottest thing in the
			// Virus C. Fold the shift into the add (ADDS takes a shifted operand) and fold the carry into
			// s, which is off the alu chain: three dependent adds become one. x64 already does the
			// equivalent with lea.
			m_asm.add(s, s, carry.get(), asmjit::arm::lsl(g_aluBitOffset));	// carry enters at the LSB of the 56-bit value
			m_asm.adds(alu, s, alu, asmjit::arm::lsl(1));

			// C is set if bit 55 of the result is cleared
			if (_updateCCR)
				ccr_update(CCRB_C, asmjit::arm::CondCode::kNotSign);
			else
				m_asm.cset(carry, asmjit::arm::CondCode::kNotSign);
		};

		// A rep/div whose divisor is a power of two and whose dividend is already in range is a shift,
		// not N dependent steps. Both are runtime properties, so the guard is emitted rather than assumed:
		// the divisor must be a power of two, and the dividend must satisfy 0 <= alu < divisor. One
		// unsigned compare covers both halves of the range test, because a negative accumulator is huge
		// when read unsigned, and it also rejects a zero divisor (which passes the power-of-two test).
		// In that domain N steps of non-restoring division produce, exactly,
		//     alu = ((alu << N) mod 2S) - S + (alu >> (log2(2S) - N)) + carry * 2^(N-1)
		// with V cleared and L untouched. Verified against the interpreter for every divisor 2^0..2^23,
		// every iteration count 1..24, both carry values, at every piecewise boundary of the domain.
		// Everything here lives in the left-aligned domain, so the quotient has to be scaled back up by
		// g_aluBitOffset while the remainder, which is already a value in that domain, does not.
		// TODO: only a power of two divisor is handled. The general case is a real division of
		// (alu << N) by 2S, which x64 could do with a single div rdx:rax while aarch64 would need a
		// different approach. Just 1 of the 8 rep/div sites in the Virus C ROM has a power of two
		// divisor and none of the other 7 show up in a profile, so measure before building it.
		const auto fastPathEnd = m_asm.newLabel();
		// Below a handful of iterations the loop is simply cheaper: a step is two cycles of latency,
		// while the closed form costs about seven regardless of N, so the crossover sits near four. No
		// shipped Virus ROM reps a div fewer than 7 times (TI/Snow use 7, 12, 16 and 24, B and C only 12
		// and 24), so the floor never rejects a real site - it only keeps the guard off code that could
		// not profit from it.
		const auto hasFastPath = _iterationCount >= 4 && _iterationCount <= 24;

		if (hasFastPath)
		{
			const auto slowPath = m_asm.newLabel();

			// addOrSub is not set up yet and s is only ever used inside a step, so both are free scratch here
			const auto t = s.get();
			const auto q = addOrSub.get();

			m_asm.sub(t, r64(sPos), asmjit::Imm(1));
			m_asm.tst(t, r64(sPos));					// S & (S-1), zero if S is a power of two or zero
			m_asm.jnz(slowPath);
			m_asm.cmp(alu, r64(sPos));
			m_asm.b(asmjit::arm::CondCode::kUnsignedGE, slowPath);	// rejects alu < 0 and S == 0 too

			m_asm.rbit(t, r64(sPos));
			m_asm.clz(t, t);							// log2(S), well defined because S != 0 here
			if (_iterationCount > 1)
				m_asm.sub(t, t, asmjit::Imm(_iterationCount - 1));
			m_asm.lsr(q, alu, t);						// q = alu >> (log2(2S) - N)
			m_asm.lsl(q, q, asmjit::Imm(g_aluBitOffset));

			m_asm.lsl(alu, alu, asmjit::Imm(_iterationCount));
			m_asm.lsl(t, r64(sPos), asmjit::Imm(1));
			m_asm.sub(t, t, asmjit::Imm(1));
			m_asm.and_(alu, t);							// (alu << N) mod 2S
			m_asm.sub(alu, alu, r64(sPos));
			m_asm.add(alu, alu, q);
			m_asm.add(alu, alu, carry.get(), asmjit::arm::lsl(_iterationCount - 1 + g_aluBitOffset));

			// C is set if bit 55 of the result is cleared
			m_asm.tst(alu, alu);
			ccr_update(CCRB_C, asmjit::arm::CondCode::kNotSign);

			// V is always cleared here and L stays untouched. This is exactly what ccrUpdateVL emits for
			// V == 0, including its compile time bookkeeping, so both paths leave the CCR state identical.
			m_asm.and_(m_dspRegs.getSR(JitDspRegs::ReadWrite), asmjit::Imm(~CCR_V));
			m_ccrDirty = static_cast<CCRMask>(m_ccrDirty & ~(CCR_L | CCR_V));

			m_asm.jmp(fastPathEnd);
			m_asm.bind(slowPath);
		}

		// The sign of the previous ALU decides BOTH which value is added (+|s| or -|s|) and what the
		// carry into the LSB is (0 or 1), so the whole step is "add one of two loop invariant values,
		// shifted". Precompute them and a step becomes csel + adds instead of cneg + add + adds.
		// Only the first step is different: its carry comes from SR, not from a previous step.
		m_asm.mov(addOrSub, asmjit::Imm(1ull << g_aluBitOffset));
		m_asm.sub(addOrSub, addOrSub, r64(sPos));

		const auto loopIterationInvariant = [&](const bool _needsTestAlu, const bool _updateCCR)
		{
			if (_needsTestAlu)
				m_asm.tst(alu, alu);
			m_asm.csel(s, r64(sPos), addOrSub.get(), asmjit::arm::CondCode::kSign);
			m_asm.adds(alu, s, alu, asmjit::arm::lsl(1));

			if (_updateCCR)
				ccr_update(CCRB_C, asmjit::arm::CondCode::kNotSign);
		};

		// loop
		if (_iterationCount <= 24)
		{
			if(_iterationCount > 1)
			{
				loopIteration(true, false);							// carry comes from SR
				for (TWord i = 1; i < _iterationCount - 1; ++i)
					loopIterationInvariant(false, false);
			}
		}
		else
		{
			RegGP lc(m_block);
			m_asm.mov(lc, asmjit::Imm(_iterationCount - 1));
			const auto start = m_asm.newLabel();
			m_asm.bind(start);
			loopIteration(true, false);
			m_asm.subs(lc, lc, asmjit::Imm(1));
			m_asm.jnz(start);
		}

		// once
		ccrUpdateVL();
		if(_iterationCount > 1)
			loopIterationInvariant(true, true);
		else
			loopIteration(true, true);

		if (hasFastPath)
			m_asm.bind(fastPathEnd);

		m_dspRegs.mask56(alu);
	}

	void JitOps::op_Not(TWord op)
	{
		const auto ab = getFieldValue<Not, Field_d>(op);

		{
			DspValue d(m_block);
			getALU1(d, ab);
			m_asm.mvn(r32(d.get()), r32(d.get()));
			m_asm.and_(d.get(), asmjit::Imm(0xffffff));
			setALU1(ab, d);

			copyBitToCCR(r32(d), 23, CCRB_N);			// Set if bit 47 of the result is set

			m_asm.test_(d.get());
			ccr_update_ifZero(CCRB_Z);					// Set if bits 47�24 of the result are 0
		}

		ccr_clear(CCR_V);								// Always cleared
	}

	void JitOps::op_Rol(TWord op)
	{
		const auto D = getFieldValue<Rol, Field_d>(op);

		DspValue r(m_block);
		getALU1(r, D);

		const RegGP prevCarry(m_block);
		ccr_getBitValue(prevCarry, CCRB_C);

		copyBitToCCR(r32(r), 23, CCRB_C);				// Set if bit 47 of the destination operand is set, and cleared otherwise

		m_asm.shl(r.get(), asmjit::Imm(1));
		ccr_n_update_by23(r64(r));						// Set if bit 47 of the result is set

		m_asm.orr(r.get(), r.get(), r32(prevCarry.get()));
		m_asm.and_(r.get(), r.get(), asmjit::Imm(0xffffff));	// drop the bit rotated out of bit 23 before testing Z
		m_asm.test_(r32(r));
		ccr_update_ifZero(CCRB_Z);							// Set if bits 47�24 of the result are 0

		setALU1(D, r);

		ccr_clear(CCR_V);									// This bit is always cleared
	}

	void JitOps::op_Ror(TWord op)
	{
		const auto D = getFieldValue<Ror, Field_d>(op);

		DspValue r(m_block);
		getALU1(r, D);

		const RegGP prevCarry(m_block);
		ccr_getBitValue(prevCarry, CCRB_C);

		copyBitToCCR(r32(r), 0, CCRB_C);				// C = bit 24 of the destination

		m_asm.shr(r.get(), asmjit::Imm(1));
		m_asm.bfi(r.get(), r32(prevCarry.get()), asmjit::Imm(23), asmjit::Imm(1));

		m_asm.test_(r32(r));
		ccr_update_ifZero(CCRB_Z);							// Set if bits 47-24 of the result are 0
		ccr_n_update_by23(r64(r));							// Set if bit 47 of the result is set

		setALU1(D, r);

		ccr_clear(CCR_V);									// This bit is always cleared
	}

	void JitOps::op_Subl(TWord op)
	{
		const auto ab = getFieldValue<Subl, Field_d>(op);

		AluRef d(m_block, ab ? 1 : 0, true, true);

		const RegGP oldBit55(m_block);
		m_asm.bitTest(d, 55 + g_aluBitOffset);
		m_asm.cset(r32(oldBit55), asmjit::arm::CondCode::kNotZero);

		aluSignextendTo64(d);
		m_asm.shl(d, asmjit::Imm(1));

		{
			const RegGP s(m_block);
			aluSignextendTo64(s, r64(m_dspRegs.getALU(ab ? 0 : 1)));

			m_asm.sub(d, s);
		}

		ccr_dirty(ab ? 1 : 0, d, static_cast<CCRMask>(CCR_E | CCR_U | CCR_N | CCR_Z));

		const RegGP newBit55(m_block);
		m_asm.bitTest(d, 55 + g_aluBitOffset);
		m_asm.cset(r32(newBit55), asmjit::arm::CondCode::kNotZero);

		m_asm.eor(r32(oldBit55), r32(oldBit55), r32(newBit55));
		copyBitToCCR(r32(oldBit55), 0, CCRB_V);

		// Carry bit note: "The Carry bit (C) is set correctly if the source operand does not overflow as a result of the left shift operation.", we do not care at the moment
		copyBitToCCR(r32(oldBit55), 0, CCRB_C);

		m_dspRegs.mask56(d);
	}
}

#endif
