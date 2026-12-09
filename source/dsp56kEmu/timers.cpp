#include "interrupts.h"
#include "peripherals.h"
#include "dsp.h"

#include "timers.h"

#include <algorithm>

namespace dsp56k
{
	uint32_t Timers::exec() noexcept
	{
		if(!m_timers[0].m_tcsr.test(Timer::M_TE) && !m_timers[1].m_tcsr.test(Timer::M_TE) && !m_timers[2].m_tcsr.test(Timer::M_TE))
		{
			m_lastClock = *m_dspInstructionCounter;
			return IPeripherals::MaxDelayCycles;
		}

		// Prescaler Counter
		// The prescaler counter is a 21-bit counter that is decremented on the rising edge of the prescaler input clock.
		// The counter is enabled when at least one of the three timers is enabled (i.e., one or more of the timer enable
		// (TE) bits are set) and is using the prescaler output as its source (i.e., one or more of the PCE bits are set).

		// If the timer runs on internal clock, the frequency is DSP / 2
		const auto clock = *m_dspInstructionCounter;

		const auto diff = clock - m_lastClock;

		if(diff < m_timerupdateInterval)
			return toInstructions(m_timerupdateInterval - diff);

		const uint32_t diffDiv2 = static_cast<uint32_t>(diff >> 1);

		// an odd instruction is half a timer clock, it counts with the next update instead of getting lost
		m_lastClock = clock - (diff & 1);

		// The prescaler is a 21 bit counter clocked by the prescaler input, reloaded from TPLR when
		// it reaches zero. Its output is one tick per TPLR+1 input clocks, and that output is what
		// clocks a timer with PCE set - a timer without PCE runs straight off the input instead.
		// Ignoring PCE and clocking everything off the input makes a prescaled timer run TPLR+1
		// times too fast, so its compare flag is set permanently rather than periodically.
		//
		// The counter only runs while at least one timer is both enabled and using its output, as
		// the comment at the top of this function already says. While nothing uses it the counter
		// holds, so an idle stretch cannot bank a remainder that makes the first tick after it early.
		bool prescalerEnabled = false;

		for (const auto& t : m_timers)
			prescalerEnabled |= t.m_tcsr.test(Timer::M_TE) && t.m_tcsr.test(Timer::M_PCE);

		uint32_t prescaled = 0;

		if(prescalerEnabled)
		{
			const uint32_t reload = (m_tplr & 0x1fffff) + 1;
			const uint64_t input = static_cast<uint64_t>(m_prescalerRemainder) + diffDiv2;

			prescaled = static_cast<uint32_t>(input / reload);
			m_prescalerRemainder = static_cast<uint32_t>(input % reload);

			// the counter counts down from the preload value, so what is left of it is the reload
			// minus however much of the current period has elapsed
			m_tpcr = reload - 1 - m_prescalerRemainder;
		}

		for(uint32_t i=0; i<3; ++i)
			execTimer(m_timers[i], i, m_timers[i].m_tcsr.test(Timer::M_PCE) ? prescaled : diffDiv2);

		if(diff > m_timerupdateInterval<<1)
			return 0;
		return toInstructions((m_timerupdateInterval << 1) - diff);
	}

	namespace
	{
		struct TimerEvents
		{
			bool compare = false;
			bool overflow = false;
		};

		/*	A timer with TRM runs in a cycle. In timer mode the counter counts from TLR up to TCPR, and the count after
			the one that reached TCPR loads TLR. In PWM mode it counts up to $FFFFFF, the wrap to zero is the overflow,
			and the count after it loads TLR. So a period is one count longer than the distance from TLR (reference
			simulator: 100 counts for TLR 0 and TCPR 99, 3249 for TLR $FFF350 and TCPR 0, 257 for PWM with TLR $FFFF00).
			The compare is the count that reaches TCPR, but never the wrap to a TCPR of zero. Advances _tcr by _counts
			and returns the events, an update reports each of them once
		*/
		TimerEvents countRestarting(TWord& _tcr, const TWord _tlr, const TWord _tcpr, const bool _pwm, uint64_t _counts)
		{
			// the value of the count before the one that loads TLR
			const TWord last = _pwm ? 0 : _tcpr;
			const uint64_t period = _pwm ? 0x1000001 - _tlr : ((_tcpr - _tlr) & 0xffffff) + 1;

			// the position of a value in the cycle, one outside of it is at period or beyond
			const auto position = [&](const TWord _value) -> uint64_t { return (_value - _tlr) & 0xffffff; };

			TimerEvents e;

			uint64_t p = position(_tcr);

			if(p >= period)
			{
				// TLR or TCPR changed after TLR was loaded: the counter counts up to the last value before it enters
				// the cycle
				const uint64_t toLast = (last - _tcr) & 0xffffff;
				const uint64_t end = _tcr + std::min(_counts, toLast);

				e.overflow = end > 0xffffff;
				e.compare = _tcpr && (_tcr < _tcpr ? end >= _tcpr : (e.overflow && (end & 0xffffff) >= _tcpr));

				if(_counts < toLast)
				{
					_tcr = static_cast<TWord>(end & 0xffffff);
					return e;
				}

				_counts -= toLast;
				p = period - 1;
			}

			// whether these counts pass a position
			const auto passes = [&](const uint64_t _q) { return p + _counts >= (_q > p ? _q : _q + period); };

			// the wrap follows $FFFFFF if the cycle runs through it and it is not the last value
			const uint64_t wrap = position(0xffffff) + 1;
			if(wrap < period && passes(wrap))
				e.overflow = true;

			const uint64_t compareAt = position(_tcpr);
			if(_tcpr && compareAt < period && passes(compareAt))
				e.compare = true;

			_tcr = static_cast<TWord>((_tlr + (p + _counts) % period) & 0xffffff);
			return e;
		}
	}

	void Timers::execTimer(Timer& _t, const uint32_t _index, uint32_t _cycles) const
	{
		if (!_t.m_tcsr.test(Timer::M_TE))
			return;

		// a prescaled timer sees no clock at all on most calls, and no clock means no compare - the
		// flag below must not be re-raised just because the counter still stands above TCPR
		if (!_cycles)
			return;

		const auto m = mode(_index);

		// in the measurement modes TCF reports an input edge, the counter is not compared against TCPR
		const bool measures = m == ModeMeasureInputWidth || m == ModeMeasureInputPeriod || m == ModeMeasurementCapture;

		TimerEvents e;

		if (_t.m_tcsr.test(Timer::M_TRM) && !measures)
		{
			TWord tcr = _t.m_tcr;
			e = countRestarting(tcr, _t.m_tlr, _t.m_tcpr, m == ModePWM, _cycles);
			_t.m_tcr = tcr;
		}
		else
		{
			// Free running. The compare event is the count on which TCR reaches TCPR, before the counter wraps or after
			// it, and the wrap to zero is the overflow, not a compare with a TCPR of zero (reference simulator)
			const TWord tcpr = _t.m_tcpr;
			const TWord before = _t.m_tcr;
			const uint64_t after = static_cast<uint64_t>(before) + _cycles;

			e.overflow = after > 0xffffff;
			const bool reached = before < tcpr ? after >= tcpr : (e.overflow && tcpr && (after & 0xffffff) >= tcpr);
			e.compare = !measures && reached;

			_t.m_tcr = static_cast<TWord>(after & 0xffffff);
		}

		if (e.overflow)
		{
			if(_t.m_tcsr.test(Timer::M_TOIE))
				injectInterrupt(Vba_TIMER0_Overflow, _index);
			else
				_t.m_tcsr.set(Timer::M_TOF);
		}

		if (e.compare)
		{
			if(_t.m_tcsr.test(Timer::M_TCIE))
				injectInterrupt(Vba_TIMER0_Compare, _index);

			_t.m_tcsr.set(Timer::M_TCF);
		}
	}

	void Timers::writeTCSR(int _index, TWord _val)
	{
//		if(_index != 2)
//			LOG("Write Timer " << _index << " TCSR: " << HEX(_val));

		auto& t = m_timers[_index];

		auto pc = m_peripherals.getDSP().getPC().var;

		// If the timer gets enabled, reset the counter register with the load register content
		if (!t.m_tcsr.test(Timer::M_TE) && bittest<TWord, Timer::M_TE>(_val))
		{
			if(!m_timers[0].m_tcsr.test(Timer::M_TE) && !m_timers[1].m_tcsr.test(Timer::M_TE) && !m_timers[2].m_tcsr.test(Timer::M_TE))
				m_lastClock = *m_dspInstructionCounter;

			// In timer (0-3) and watchdog (9-10) modes, the counter is preloaded with the TLR value after
			// the TE bit is set and the first internal or external clock signal is received.
			const auto m = mode(_index);
			if(m <= 3 || m == ModeWatchdogPulse || m == ModeWatchdogToggle)
				t.m_tcr = t.m_tlr;

		}
		else if (t.m_tcsr.test(Timer::M_TE) && !bittest<TWord, Timer::M_TE>(_val))
		{
			// force clear of overflow and compare flags below
			_val |= (1<<Timer::M_TOF);
			_val |= (1<<Timer::M_TCF);
//			const auto dsr0 = static_cast<Peripherals56362&>(m_peripherals).getDMA().getDSR(0);
//			LOG("Timer " << _index << " disabled, TCR=" << HEX(t.m_tcr) << ", DSR0=" << dsr0 << ", TPCR=" << HEX(t.m_tcpr));
		}

		timerFlagReset<Timer::M_TOF>(t.m_tcsr, _val);
		timerFlagReset<Timer::M_TCF>(t.m_tcsr, _val);

		// DI is read only, it follows the TIO pin
		constexpr TWord di = 1 << Timer::M_DI;
		t.m_tcsr = (_val & ~di) | (static_cast<TWord>(t.m_tcsr) & di);
	}

	void Timers::setInputPin(const int _index, const bool _level)
	{
		auto& t = m_timers[_index];

		const bool old = t.m_tcsr.test(Timer::M_DI) != 0;

		if(_level)
			t.m_tcsr.set(Timer::M_DI);
		else
			t.m_tcsr.clear(Timer::M_DI);

		if(old == _level || !t.m_tcsr.test(Timer::M_TE) || mode(_index) != ModeMeasurementCapture)
			return;

		// capture: INV clear selects the rising edge of TIO, INV set the falling one
		const bool rising = _level;
		if(rising == (t.m_tcsr.test(Timer::M_INV) != 0))
			return;

		if(t.m_tcsr.test(Timer::M_TCIE))
			injectInterrupt(Vba_TIMER0_Compare, static_cast<uint32_t>(_index));

		t.m_tcsr.set(Timer::M_TCF);
	}

	void Timers::writeTLR(int _index, TWord _val)
	{
		m_timers[_index].m_tlr = _val;
		LOG("Write Timer " << _index << " TLR: " << HEX(_val));
	}

	void Timers::writeTCPR(int _index, TWord _val)
	{
		m_timers[_index].m_tcpr = _val;
//		LOG("Write Timer " << _index << " TCPR: " << HEX(_val));
	}

	void Timers::writeTCR(int _index, TWord _val)
	{
		m_timers[_index].m_tcr = _val;
		LOG("Write Timer " << _index << " TCR: " << HEX(_val));
	}

	void Timers::writeTPLR(TWord _val)
	{
		m_tplr = _val;
		LOG("Write Timer TPLR " << ": " << HEX(_val));
	}

	void Timers::writeTPCR(TWord _val)
	{
		// "The TPCR is a 24-bit read-only register that reflects the current value in the prescaler
		// counter", DSP56362 UM p201. A write has no effect - and now that exec() derives the count
		// from the prescaler remainder, storing one here would be overwritten on the next call anyway
		LOG("Write Timer TPCR " << ": " << HEX(_val) << ", ignored, the register is read only");
	}

	void Timers::setDSP(const DSP* _dsp)
	{
		m_dspInstructionCounter = m_clockSource == EsxiClock::ClockSource::Cycles ? &_dsp->getCycles() : &_dsp->getInstructionCounter();
		m_lastClock = *m_dspInstructionCounter;
	}

	void Timers::setClockSource(const EsxiClock::ClockSource _clockSource)
	{
		m_clockSource = _clockSource;
		setDSP(&m_peripherals.getDSP());
	}

	void Timers::setTimerUpdateInterval(const TWord _instructions)
	{
		m_timerupdateInterval = _instructions;
	}

	void Timers::setSymbols(Disassembler& _disasm) const
	{
		constexpr std::pair<int,const char*> symbols[] =
		{
			// Timers
			{M_TCSR0, "M_TCSR0"},
			{M_TLR0	, "M_TLR0"},
			{M_TCPR0, "M_TCPR0"},
			{M_TCR0	, "M_TCR0"},
			{M_TCSR1, "M_TCSR1"},
			{M_TLR1	, "M_TLR1"},
			{M_TCPR1, "M_TCPR1"},
			{M_TCR1	, "M_TCR1"},
			{M_TCSR2, "M_TCSR2"},
			{M_TLR2	, "M_TLR2"},
			{M_TCPR2, "M_TCPR2"},
			{M_TCR2	, "M_TCR2"},
			{M_TPLR	, "M_TPLR"},
			{M_TPCR	, "M_TPCR"},
		};

		for (const auto& symbol : symbols)
			_disasm.addSymbol(Disassembler::MemX, symbol.first, symbol.second);

		for(uint32_t i=0; i<m_timers.size(); ++i)
		{
			_disasm.addSymbol(Disassembler::MemP, m_vbaBase + (i<<2)    , "int_timer" + std::to_string(i) + "_compare");
			_disasm.addSymbol(Disassembler::MemP, m_vbaBase + (i<<2) + 2, "int_timer" + std::to_string(i) + "_overflow");
		}
	}

	void Timers::injectInterrupt(const TWord _vba, const uint32_t _index) const
	{
		const auto offset = Vba_TIMER0_Compare - m_vbaBase;
		m_peripherals.getDSP().injectInterrupt(offset + _vba + (_index << 2));
	}
}
