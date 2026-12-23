#pragma once

#include "esaiclock.h"
#include "types.h"

#include "dsp56kBase/bitfield.h"

namespace dsp56k
{
	class Timers;
	class IPeripherals;

	class Timer
	{
		friend class Timers;

	public:
		enum TcsrBits
		{
			M_TE = 0,								// Timer Enable
			M_TOIE = 1,								// Timer Overflow Interrupt Enable
			M_TCIE = 2,								// Timer Compare Interrupt Enable

			// Timer Control Bits
			M_TC0 = 4,								// Timer Control 0
			M_TC1 = 5,								// Timer Control 1
			M_TC2 = 6,								// Timer Control 2
			M_TC3 = 7,								// Timer Control 3			
			M_TC = 0xF0,							// Timer Control Mask (TC0-TC3)

			M_INV = 8,								// Inverter Bit
			M_TRM = 9,								// Timer Restart Mode

			M_DIR = 11,								// Direction Bit
			M_DI = 12,								// Data Input
			M_DO = 13,								// Data Output

			M_PCE = 15,								// Prescaled Clock Enable

			M_TOF = 20,								// Timer Overflow Flag
			M_TCF = 21,								// Timer Compare Flag
		};

	private:
		TWord m_tlr = 0;							// Timer Load Register
		TWord m_tcpr = 0;							// Timer Compare Register
		TWord m_tcr = 0;							// Timer Count Register

		Bitfield<TWord, TcsrBits, 22> m_tcsr;		// Timer Control/Status Register
	};

	class Timers
	{
	public:
		enum Addresses
		{
			// Register Addresses Of TIMER0
			M_TCSR0 = 0xFFFF8F,						// TIMER0 Control/Status Register
			M_TLR0 = 0xFFFF8E,						// TIMER0 Load Reg
			M_TCPR0 = 0xFFFF8D,						// TIMER0 Compare Register
			M_TCR0 = 0xFFFF8C,						// TIMER0 Count Register

			// Register Addresses Of TIMER1
			M_TCSR1 = 0xFFFF8B,						// TIMER1 Control/Status Register
			M_TLR1 = 0xFFFF8A,						// TIMER1 Load Reg
			M_TCPR1 = 0xFFFF89,						// TIMER1 Compare Register
			M_TCR1 = 0xFFFF88,						// TIMER1 Count Register

			// Register Addresses Of TIMER2
			M_TCSR2 = 0xFFFF87,						// TIMER2 Control/Status Register
			M_TLR2 = 0xFFFF86,						// TIMER2 Load Reg
			M_TCPR2 = 0xFFFF85,						// TIMER2 Compare Register
			M_TCR2 = 0xFFFF84,						// TIMER2 Count Register

			M_TPLR = 0xFFFF83,						// TIMER Prescaler Load Register
			M_TPCR = 0xFFFF82,						// TIMER Prescalar Count Register
		};

		// Timer Prescaler Register Bit Flags
		enum PrescalerBits
		{			
			M_PS = 0x600000,						// Prescaler Source Mask
			M_PS0 = 21,
			M_PS1 = 22,
		};

		enum TimerMode
		{
			ModeGpio,
			ModePulse,
			ModeToggle,
			ModeEventCounter,
			ModeMeasureInputWidth,
			ModeMeasureInputPeriod,
			ModeMeasurementCapture,
			ModePWM,
			ModeReserved8,
			ModeWatchdogPulse,
			ModeWatchdogToggle,
			ModeReserved11,
			ModeReserved12,
			ModeReserved13,
			ModeReserved14,
			ModeReserved15
		};

		Timers(IPeripherals& _peripherals, const TWord _vbaBase) : m_peripherals(_peripherals), m_vbaBase(_vbaBase) {}
		uint32_t exec() noexcept
		{
			const auto diff = *m_dspInstructionCounter - m_lastClock;
			if(diff < m_timerupdateInterval)
				return toInstructions(m_timerupdateInterval - diff);
			return execUpdate();
		}
		void execTimer(Timer& _t, uint32_t _index, uint32_t _cycles) const;

		void writeTCSR(int _index, TWord _val);

		void writeTLR(int _index, TWord _val);

		void writeTCPR(int _index, TWord _val);

		void writeTCR(int _index, TWord _val);

		void writeTPLR(TWord _val);

		void writeTPCR(TWord _val);

		const TWord& readTCSR(int _index) const			{ return m_timers[_index].m_tcsr; }

		const TWord& readTLR(int _index) const			{ return m_timers[_index].m_tlr; }
		const TWord& readTCPR(int _index) const			{ return m_timers[_index].m_tcpr; }
		const TWord& readTCR(int _index) const			{ return m_timers[_index].m_tcr; }

		const TWord& readTPLR() const					{ return m_tplr; }
		const TWord& readTPCR() const					{ return m_tpcr; }

		// Level of the TIO pin of a timer, as seen by the DI bit of its TCSR. In capture mode the selected edge
		// sets TCF. ponytail: the other input modes (event counter, width, period) do not react to the pin yet
		void setInputPin(int _index, bool _level);

		void setDSP(const DSP* _dsp);

		// What the timers count. The chip clocks them with half the core clock, which is Cycles. Instructions is the
		// default because devices were tuned with it, and it runs a timer two to three times too slow
		void setClockSource(EsxiClock::ClockSource _clockSource);

		void setTimerUpdateInterval(const TWord _instructions);

		void setSymbols(Disassembler& _disasm) const;

	private:
		template<Timer::TcsrBits B> static void timerFlagReset(const Bitfield<unsigned, Timer::TcsrBits, 22>& _tcsr, TWord& _val)
		{
			// This is so WTF. Why not clearing it when writing a 0???

			// The TOF/TCF bit is set to indicate that counter overflow has occurred. This bit is cleared by writing a 1 to the
			// TOF/TCF bit. Writing a 0 to the TOF/TCF bit has no effect.
			if(!_tcsr.test(B))
				return;

			if(bittest<TWord, B>(_val))
				_val &= ~(1<<B);
			else
				_val |= (1<<B);
		}

		TimerMode mode(const uint32_t _index) const
		{
			const TWord v = m_timers[_index].m_tcsr;
			return static_cast<TimerMode>((v & Timer::M_TC) >> 4);
		}

		void injectInterrupt(TWord _vba, uint32_t _index) const;

		uint32_t execUpdate() noexcept;

		// The peripherals are scheduled in instructions, which take about three cycles each. A delay in cycles is cut to a
		// quarter to call back early rather than late: an early call finds nothing to do yet and asks again
		uint32_t toInstructions(const uint64_t _delay) const
		{
			return static_cast<uint32_t>(m_clockSource == EsxiClock::ClockSource::Cycles ? _delay >> 2 : _delay);
		}

		const uint64_t* m_dspInstructionCounter = nullptr;
		TWord m_timerupdateInterval = 2048;
		EsxiClock::ClockSource m_clockSource = EsxiClock::ClockSource::Instructions;

		IPeripherals& m_peripherals;
		const TWord m_vbaBase;

		TWord m_tplr = 0;							// Timer Prescaler Load
		TWord m_tpcr = 0;							// Timer Prescaler Count

		// prescaler input clocks that did not make up a whole prescaler output tick yet, carried
		// into the next exec so a long TPLR period is not lost to truncation every time round
		uint32_t m_prescalerRemainder = 0;

		uint64_t m_lastClock = 0;
		std::array<Timer,3> m_timers;
	};
}
