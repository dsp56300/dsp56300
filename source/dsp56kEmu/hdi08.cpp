#include "dsp.h"
#include "interrupts.h"
#include "hdi08.h"

namespace dsp56k
{
	bool is56303(IPeripherals& _peripherals)
	{
		return dynamic_cast<Peripherals56303*>(&_peripherals) != nullptr;
	}

	Dma* getDma(IPeripherals& _peripherals)
	{
		if(auto* p = dynamic_cast<Peripherals56303*>(&_peripherals))
			return &p->getDMA();

		if(auto* p = dynamic_cast<Peripherals56362*>(&_peripherals))
			return &p->getDMA();

		return nullptr;
	}

	HDI08::HDI08(IPeripherals& _peripheral)
	: m_periph(_peripheral)
	, m_pendingTXInterrupts(0)
	, m_rxRateLimit(200)
	, m_dmaReqSourceReceive (is56303(_peripheral) ? DmaChannel::RequestSource::Hi08ReceiveDataFull : DmaChannel::RequestSource::HostReceiveData)
	, m_dmaReqSourceTransmit(is56303(_peripheral) ? DmaChannel::RequestSource::Hi08TransmitDataEmpty : DmaChannel::RequestSource::HostTransmitData)
	, m_dma(getDma(_peripheral))
	{
	}

	TWord HDI08::readStatusRegister()
	{
		// Toggle HDI8 "Receive Data Full" bit
		if(m_dataRX.empty())
			m_hsr.fetch_and(~(uint64_t(1) << HSR_HRDF), std::memory_order_release);
		else
			m_hsr.fetch_or(TWord(1) << HSR_HRDF, std::memory_order_release);

		// Apply pending host flags only while the latch and HSR still match.
		auto state = m_hsr.load(std::memory_order_acquire);
		while(true)
		{
			const auto hf01 = static_cast<int32_t>(state >> 32);
			if(hf01 < 0)
				return static_cast<TWord>(state);

			const auto next = (uint64_t(0xffffffff) << 32) |
				((state & uint64_t(0xffffffe7)) | static_cast<uint32_t>(hf01));
			if(m_hsr.compare_exchange_weak(state, next, std::memory_order_acq_rel, std::memory_order_acquire))
			{
				m_callbackHostStateChanged();
				return static_cast<TWord>(m_hsr.load(std::memory_order_acquire));
			}
		}
	}

	uint32_t HDI08::exec() noexcept
	{
		if (!bittest(m_hpcr, HPCR_HEN)) 
			return IPeripherals::MaxDelayCycles;

		if (!m_waitServeRXInterrupt && !m_dataRX.empty() && (rxInterruptEnabled() || hasDmaReceiveTrigger()))
		{
			const auto clock = m_periph.getDSP().getInstructionCounter();

			const auto d = clock - m_lastRXClock;
			if(d >= m_rxRateLimit)
			{
				if(rxInterruptEnabled())
					m_periph.getDSP().injectInterrupt(Vba_Host_Receive_Data_Full);
				m_lastRXClock = clock;
				m_waitServeRXInterrupt = true;
				dmaTriggerReceive();
//				LOG("Wait serve interrupt");
				return 0;
			}
			return static_cast<uint32_t>(m_rxRateLimit - d);
		}
		if(m_transmitDataAlwaysEmpty)
		{
			if (m_pendingTXInterrupts > 0)
			{
				const auto interruptEnabled = txInterruptEnabled();
				const auto dmaTriggered = dmaTriggerTransmit();

				if(interruptEnabled || dmaTriggered)
				{
					--m_pendingTXInterrupts;
					m_hsr.fetch_or(TWord(1) << HSR_HTDE, std::memory_order_release);

					if(interruptEnabled)
						m_periph.getDSP().injectInterrupt(Vba_Host_Transmit_Data_Empty);
				}
//				LOG("HTDE=1");
			}
		}
		else
		{
			if (m_dataTX.empty())
			{
				const auto hadHTDE = bittest(m_hsr.load(std::memory_order_acquire), HSR_HTDE);
				const auto injectInterrupt = txInterruptEnabled() && !hadHTDE;
				m_hsr.fetch_or(TWord(1) << HSR_HTDE, std::memory_order_release);
//				if(!hadHTDE)
//					LOG("HTDE=1");
				if (injectInterrupt)
				{
//					LOG("Inject HTDE");
					m_periph.getDSP().injectInterrupt(Vba_Host_Transmit_Data_Empty);
				}
				if(!hadHTDE)
				{
					dmaTriggerTransmit();
				}
			}
		}

		return IPeripherals::MaxDelayCycles;
	}

	TWord HDI08::readRX(const Instruction _inst)
	{
		m_periph.setDelayCycles(0);

		if (m_dataRX.empty())
		{
			LOG("Empty read, PC=" << HEX(m_periph.getDSP().getPC().toWord()) << ", processingMode=" << m_periph.getDSP().getProcessingMode());
			m_waitServeRXInterrupt = false;
			return 0;
		}

		TWord res;

		switch (_inst)
		{
		case Btst_pp:
		case Btst_D:
		case Btst_qq:
		case Btst_ea:
		case Btst_aa:
			res = m_dataRX.front();
//			LOG("HDI08 RX = " << HEX(res) << " (non-pop because op is bit test)");
			break;
		default:
			res = m_dataRX.pop_front();
			m_waitServeRXInterrupt = false;
			m_callbackRx();
//			LOG("HDI08 RX = " << HEX(res) << " (pop)");
			break;
		}

		return res;
	}

	void HDI08::writeRX(const TWord* _data, const size_t _count)
	{
		for (size_t i = 0; i < _count; ++i)
		{
			m_dataRX.waitNotFull();
			const auto d = _data[i] & 0x00ffffff;
//			LOG("Write RX: " << HEX(d));
			m_dataRX.push_back(d);
		}
		m_periph.setDelayCycles(0);
	}

	void HDI08::clearRX()
	{
		m_dataRX.clear();
		m_periph.setDelayCycles(0);
	}

	void HDI08::setHostFlags(const uint8_t _flag0, const uint8_t _flag1)
	{
		const auto flags = (uint64_t(_flag0 & 1) << HSR_HF0) | (uint64_t(_flag1 & 1) << HSR_HF1);
		auto state = m_hsr.load(std::memory_order_acquire);
		do
		{
			// Publish the complete pair and cancel the pending latch together.
			const auto next = (uint64_t(0xffffffff) << 32) | (state & uint64_t(0xffffffe7)) | flags;
			if(m_hsr.compare_exchange_weak(state, next, std::memory_order_acq_rel, std::memory_order_acquire))
				break;
		} while(true);

//		LOG("Write HostFlags, HSR " << HEX(m_hsr.load(std::memory_order_acquire)));
	}

	void HDI08::setHostFlagsWithWait(const uint8_t _flag0, const uint8_t _flag1)
	{
		const auto hsr = m_hsr.load(std::memory_order_acquire);
		const auto target = (_flag0 ? 1:0) | (_flag1 ? 2:0);
		if (((hsr>>3)&3) == target) 
			return;
		waitUntilBufferEmpty();
		setHostFlags(_flag0, _flag1);
	}

	void HDI08::waitUntilBufferEmpty() const
	{
		while (hasRXData())
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}

	bool HDI08::needsToWaitForHostFlags(const uint8_t _flag0, const uint8_t _flag1) const
	{
		const auto target = (_flag0?1:0) | (_flag1?2:0);
		const auto hsr = m_hsr.load(std::memory_order_acquire);
		if (((hsr>>3)&3)==target) 
			return false;
		return hasRXData();
	}

	void HDI08::reset()
	{
		m_hcr.store(0, std::memory_order_relaxed);
		m_hpcr = 0;
		m_hsr.fetch_and(~uint64_t(0xffffffff), std::memory_order_release);
		m_hsr.fetch_or(TWord(1) << HSR_HTDE, std::memory_order_release);
		m_hddr = 0;
		// m_hdr is not affected by reset
	}

	bool HDI08::dataRXFull() const
	{
		return m_dataRX.full();
	}

	void HDI08::injectHostCommand(const TWord _vector)
	{
		m_periph.getDSP().injectExternalInterrupt(_vector);
	}

	bool HDI08::hostCommandsFull() const
	{
		return m_periph.getDSP().pendingExternalInterruptsFull();
	}

	TWord HDI08::readHDR() const
	{
//		LOG("Read HDR: " << HEX(m_hdr));
		return m_hdr;
	}

	void HDI08::writeHDR(TWord _val)
	{
//		LOG("Write HDR: " << HEX(_val));
		m_hdr = _val;

		if(m_callbackWriteHDR)
			m_callbackWriteHDR(_val);
	}

	TWord HDI08::readHDDR() const
	{
		LOG("Read HDDR: " << HEX(m_hdr));
		return m_hddr;
	}

	void HDI08::writeHDDR(TWord _val)
	{
		LOG("Write HDDR: " << HEX(_val));
		m_hddr = _val;
	}

	void HDI08::setSymbols(Disassembler& _disasm)
	{
		constexpr std::pair<int,const char*> symbols[] =
		{
			// HDI08
			{HCR,	"M_HCR"},
			{HSR,	"M_HSR"},
			{HPCR,	"M_HPCR"},
			{HBAR,	"M_HBAR"},
			{HORX,	"M_HORX"},
			{HOTX,	"M_HOTX"},
			{HDDR,	"M_HDDR"},
			{HDR,	"M_HDR"}
		};

		for (const auto& symbol : symbols)
			_disasm.addSymbol(Disassembler::MemX, symbol.first, symbol.second);

		_disasm.addBitSymbol(Disassembler::MemX, HSR, HSR_HRDF, "HSR_HRDF");
		_disasm.addBitSymbol(Disassembler::MemX, HSR, HSR_HTDE, "HSR_HTDE");
		_disasm.addBitSymbol(Disassembler::MemX, HSR, HSR_HCP , "HSR_HCP");
		_disasm.addBitSymbol(Disassembler::MemX, HSR, HSR_HF0 , "HSR_HF0");
		_disasm.addBitSymbol(Disassembler::MemX, HSR, HSR_HF1 , "HSR_HF1");
		_disasm.addBitSymbol(Disassembler::MemX, HSR, HSR_DMA , "HSR_DMA");

		_disasm.addBitSymbol(Disassembler::MemX, HPCR, HPCR_HEN, "HPCR_HEN");

		_disasm.addBitSymbol(Disassembler::MemX, HCR, HCR_HRIE, "HCR_HRIE");
		_disasm.addBitSymbol(Disassembler::MemX, HCR, HCR_HTIE, "HCR_HTIE");
		_disasm.addBitSymbol(Disassembler::MemX, HCR, HCR_HCIE, "HCR_HCIE");

		_disasm.addBitSymbol(Disassembler::MemX, HCR, HCR_HF2, "HCR_HF2");
		_disasm.addBitSymbol(Disassembler::MemX, HCR, HCR_HF3, "HCR_HF3");

		_disasm.addBitSymbol(Disassembler::MemX, HCR, HCR_HDM0, "HCR_HDM0");
		_disasm.addBitSymbol(Disassembler::MemX, HCR, HCR_HDM1, "HCR_HDM1");
		_disasm.addBitSymbol(Disassembler::MemX, HCR, HCR_HDM2, "HCR_HDM2");

		_disasm.addSymbol(Disassembler::MemP, Vba_Host_Receive_Data_Full, "int_hdi08_receiveDataFull");
		_disasm.addSymbol(Disassembler::MemP, Vba_Host_Command, "int_hdi08_hostCommand");
		_disasm.addSymbol(Disassembler::MemP, Vba_Host_Transmit_Data_Empty, "int_hdi08_transmitDataEmpty");
	}

	void HDI08::injectTXInterrupt()
	{
		++m_pendingTXInterrupts;
	}

	uint32_t HDI08::readTX()
	{
		m_dataTX.waitNotEmpty();
		if(!m_transmitDataAlwaysEmpty)
			m_periph.setDelayCycles(0);
		return m_dataTX.pop_front();
	}

	void HDI08::writeTX(const TWord _val)
	{
		if(!m_transmitDataAlwaysEmpty && !m_dataTX.empty())
		{
			// A DSP that writes faster than the host reads overwrites its own word, exactly as the hardware
			// does. Only a different word is worth a line: a program that answers the same value in a loop
			// logged several hundred thousand times per second and starved the emulation of everything else.
			if(m_dataTX.front() != _val)
				LOG("Write HDI08 HOTX: Discarding " << HEX(m_dataTX.front()) << ", HOTX is full, replacing with " << HEX(_val));
			m_dataTX.front() = _val;
			return;
		}

		m_dataTX.waitNotFull();
		m_dataTX.push_back(_val);

//		LOG("Write HDI08 HOTX " << HEX(_val));
//		LOG("HTDE=0");
		m_hsr.fetch_and(~(uint64_t(1) << HSR_HTDE), std::memory_order_release);

		if(m_transmitDataAlwaysEmpty)
			injectTXInterrupt();

		if(m_callbackTx)
			m_callbackTx();

		m_periph.setDelayCycles(0);
	}

	void HDI08::writeControlRegister(TWord _val)
	{
//		LOG("Write HDI08 HCR " << HEX(_val) << ", pc=" << HEX(m_periph.getDSP().getPC().toWord()));

		const auto hadTXInterrupt = txInterruptEnabled();
		const auto hadRXInterrupt = rxInterruptEnabled();
		m_hcr.store(_val, std::memory_order_release);

		m_callbackHostStateChanged();

		const auto hasTXInterrupt = txInterruptEnabled();
		const auto hasRXInterrupt = rxInterruptEnabled();

		if(!hadTXInterrupt && hasTXInterrupt && dsp56k::bittest<TWord, HSR_HTDE>(m_hsr.load(std::memory_order_acquire)))
		{
			if(m_transmitDataAlwaysEmpty)
				++m_pendingTXInterrupts;
			else
				m_hsr.fetch_and(~(uint64_t(1) << HSR_HTDE), std::memory_order_release);	// force inject
		}

		m_periph.setDelayCycles(0);

		return;

		if(!hadTXInterrupt && hasTXInterrupt)
		{
			LOG("HTDE interrupt enabled");
		}
		else if(hadTXInterrupt && !hasTXInterrupt)
		{
			LOG("HTDE interrupt disabled");
		}

		if(!hadRXInterrupt && hasRXInterrupt)
		{
			LOG("RX interrupt enabled");
		}
		else if(hadRXInterrupt && !hasRXInterrupt)
		{
			LOG("RX interrupt disabled");
		}
	}

	void HDI08::writeStatusRegister(TWord)
	{
		// HSR is read-only for the DSP: HRDF, HTDE and HCP are status, HF0 and HF1 belong to the host. A BSET or BCLR on
		// it wrote back what it had read, and could set a host flag again that the host had just cleared, or corrupt
		// HTDE (helica1, dsp56300 PR #15). Nothing changes, so the peripherals need not run early either
	}

	void HDI08::writePortControlRegister(const TWord _val)
	{
		LOG("Write HDI08 HPCR " << HEX(_val));
		m_hpcr = _val;
		m_periph.setDelayCycles(0);
	}

	bool HDI08::dmaTriggerReceive() const
	{
		if(!m_dma)
			return false;
		return m_dma->trigger(m_dmaReqSourceReceive);
	}

	bool HDI08::dmaTriggerTransmit() const
	{
		if(!m_dma)
			return false;
		return m_dma->trigger(m_dmaReqSourceTransmit);
	}

	bool HDI08::hasDmaReceiveTrigger() const
	{
		if(!m_dma)
			return false;
		return m_dma->hasTrigger(m_dmaReqSourceReceive);
	}
};
