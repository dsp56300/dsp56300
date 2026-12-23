#pragma once

#include <algorithm>
#include <functional>
#include <limits>
#include <vector>

#include "types.h"

namespace dsp56k
{
	class Peripherals56303;
	class Peripherals56362;
	class Esxi;
	class IPeripherals;
	class DSP;

	class EsxiClock
	{
	public:
		enum class ClockSource
		{
			Instructions,
			Cycles
		};

		static constexpr uint32_t MaxEsais = 2;

		EsxiClock(IPeripherals& _peripherals);

		uint32_t exec() noexcept
		{
			if(!m_enabled)
				return std::numeric_limits<uint32_t>::max();

			// most calls come before the next slot is due
			const auto diff = *m_dspInstructionCounter - m_lastClock;
			if(diff < m_cyclesPerSample)
				return instructionsForCycles(static_cast<uint32_t>(m_cyclesPerSample - diff));

			return execSlot();
		}

		void setPCTL(TWord _val);
		TWord getPCTL() const { return m_pctl; }

		void setSamplerate(uint32_t _samplerate);
		void setCyclesPerSample(uint32_t _cyclesPerSample);
		void setExternalClockFrequency(uint32_t _freq);
		void setEnabled(const bool _enabled)
		{
			if(m_enabled == _enabled)
				return;
			m_enabled = _enabled;
			if(m_enabled && m_dspInstructionCounter)
				restartClock();
		}
		bool isEnabled() const { return m_enabled; }

		void setEsaiDivider(Esxi* _esai, TWord _divider)
		{
			setEsaiDivider(_esai, _divider, _divider);
		}
		void setEsaiDivider(Esxi* _esai, TWord _dividerTX, TWord _dividerRX);
		bool setEsaiCounter(const Esxi* _esai, int _counter)
		{
			return setEsaiCounter(_esai, _counter, _counter);
		}
		bool setEsaiCounter(const Esxi* _esai, int _counterTX, int _counterRX);

		bool setSpeedPercent(uint32_t _percent = 100);

		auto getClockSource() const			{ return m_clockSource; }
		auto getCyclesPerSample() const		{ return m_cyclesPerSample; }
		auto getExternalClockFrequency() const { return m_externalClockFrequency; }
		auto getSpeedInHz() const			{ return m_speedHz; }
		auto getSpeedPercent() const		{ return m_speedPercent; }

		void setDSP(const DSP* _dsp);
		void setClockSource(ClockSource _clockSource);

		void restartClock();

		TWord getRemainingInstructionsForFrameSync() const;

		// the instructions until the next slot, none if the flag the DSP spins on already has the value it waits for
		template<bool ExpectedResult> TWord getRemainingInstructionsUntil(const bool _flag) const
		{
			return _flag == ExpectedResult ? 0 : getRemainingInstructionsForFrameSync();
		}

		// Called on the DSP thread once per slot of the serial clock, after every transmitter and receiver has been
		// served. For a board that derives a signal from the serial clock, a sample clock that is a fixed number of
		// slots long for example, and needs it on the exact slot
		using TickCallback = std::function<void()>;
		void setTickCallback(TickCallback _callback) { m_tickCallback = std::move(_callback); }

	protected:
		auto getDspInstructionCounter() const { return *m_dspInstructionCounter; }
		auto getLastClock() const { return m_lastClock; }
		const auto& getEsais() const { return m_esais; }
		const auto& getPeripherals() const { return m_periph; }

	private:
		uint32_t execSlot() noexcept;
		uint32_t instructionsForCycles(uint32_t _cycles) noexcept;
		void setClockSource(const DSP* _dsp, ClockSource _clockSource);

		void updateCyclesPerSample();

		const uint64_t* m_dspInstructionCounter = nullptr;	// what the clock counts, one of the two below
		const uint64_t* m_instructions = nullptr;
		const uint64_t* m_cycles = nullptr;
		uint64_t m_lastClock = 0;
		uint32_t m_cyclesPerSample = 2133;				// estimated cycles per sample before calculated

		ClockSource m_clockSource = ClockSource::Instructions;

		// measured instructions per cycle, to convert a cycle delay into the instruction count the DSP paces by
		static constexpr uint32_t g_ratioShift = 16;			// fixed point fraction of the reciprocal
		static constexpr uint32_t g_ratioWindow = 16;			// instructions to measure over before it is updated
		uint64_t m_ratioInstructions = 0;
		uint64_t m_ratioCycles = 0;
		uint32_t m_instructionsPerCycle = (1u << g_ratioShift) / 2;

		IPeripherals& m_periph;

		uint32_t m_fixedCyclesPerSample = 0;
		uint32_t m_samplerate = 0;
		TWord m_pctl = 0;
		uint32_t m_externalClockFrequency = 12000000;	// Hz

		uint64_t m_speedHz = 0;							// DSP clock speed in Hertz
		uint32_t m_speedPercent = 100;					// 100% = regular operation, overclock/underclock otherwise
		bool m_enabled = true;

		struct Clock
		{
			uint32_t divider = 0;
			int32_t counter = 0;
		};

		struct EsaiEntry
		{
			Esxi* esai = nullptr;

			Clock tx;
			Clock rx;

			uint64_t requestTime = 0;					// while a request of it is pending: when the slot that raised it came
		};

		std::vector<EsaiEntry> m_esais;

		TickCallback m_tickCallback;
	};

	/*	The DSP paces its peripherals by the instruction counter, so a clock that counts cycles has to convert its
		delay. The ratio is not fixed - regular code runs about three cycles per instruction and a loop that polls a
		peripheral register runs far more - so it is measured over the interval since the last call instead of
		assumed to be two. Assuming two returned a deadline about one and a half times too long, the DSP overran it
		by that much, and a clock that found itself a slot behind caught up at the speed of the DSP: two slots ran
		an instruction apart. Firmware that writes its transmit register right after it sees the frame sync and then
		arms a DMA channel for the rest of the frame found the frame moved on in between and sent its whole stream
		one slot late, on a few percent of boots.

		The estimate is rounded to be early rather than late, so the clock is served on the instruction its slot
		belongs to or slightly before, never after.
	*/
	inline uint32_t EsxiClock::instructionsForCycles(const uint32_t _cycles) noexcept
	{
		if(m_clockSource == ClockSource::Instructions)
			return _cycles;

		const auto instructions = *m_instructions;

		// DSP::resetHW starts both counters over. The deltas below would wrap and the ratio come out of two
		// numbers that are each nearly the whole range, which is any value at all - measured once as a full
		// cycle per instruction, which is the deadline three times too long that this conversion exists to
		// avoid. Start the measurement over with the counters. The reciprocal keeps its last measured value
		// rather than falling back to the assumption of two: the DSP runs the same code after a reset, and a
		// window later it is measured again either way.
		if(instructions < m_ratioInstructions)
		{
			m_ratioInstructions = instructions;
			m_ratioCycles = *m_cycles;
		}

		const auto deltaInstructions = instructions - m_ratioInstructions;

		// This runs for every slot, so the ratio is measured over a window and kept as a reciprocal: what is left
		// per call is a multiply. The window also keeps the estimate out of the noise of a single instruction.
		if(deltaInstructions >= g_ratioWindow)
		{
			const auto cycles = *m_cycles;
			const auto deltaCycles = cycles - m_ratioCycles;

			m_ratioInstructions = instructions;
			m_ratioCycles = cycles;

			// round the ratio up and its reciprocal down, so the estimate never claims the DSP is slower than it is
			const auto cyclesPerInstruction = std::max(static_cast<uint64_t>(1), (deltaCycles + deltaInstructions - 1) / deltaInstructions);
			m_instructionsPerCycle = static_cast<uint32_t>((1u << g_ratioShift) / cyclesPerInstruction);
		}

		return static_cast<uint32_t>((static_cast<uint64_t>(_cycles) * m_instructionsPerCycle) >> g_ratioShift);
	}

	class EsaiClock : public EsxiClock
	{
	public:
		EsaiClock(Peripherals56362& _peripherals);
	};

	class EssiClock : public EsxiClock
	{
	public:
		EssiClock(Peripherals56303& _peripherals);
	};
}
