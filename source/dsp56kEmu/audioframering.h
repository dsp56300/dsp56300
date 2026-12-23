#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <new>

#include "dsp56kBase/mmuhelper.h"
#include "dsp56kBase/semaphore.h"

namespace dsp56k
{
	// Blocking single producer, single consumer ring of audio frames, stored slot by slot. A frame has room for 32 slots
	// while boards use two or three, a ring of whole frames cycles through ten times the memory that holds data.
	template<typename TFrame, size_t C> class AudioFrameRing
	{
		using Slot = typename TFrame::Slot;

		static constexpr uint32_t MaxSlots = static_cast<uint32_t>(std::tuple_size_v<typename TFrame::Data>);

		static_assert((C&(C-1)) == 0, "C needs to be power of two");

	public:
		AudioFrameRing() : m_sizes(allocate<uint8_t>(C)), m_slots(allocate<Slot>(C * MaxSlots)), m_readSem(0), m_writeSem(static_cast<int>(C))
		{
		}

		constexpr static size_t capacity()	{ return C; }
		bool empty() const					{ return size() == 0; }
		bool full() const					{ return size() >= C; }
		size_t size() const					{ return m_writeCount.load(std::memory_order_acquire) - m_readCount.load(std::memory_order_acquire); }

		void push_back(const TFrame& _frame)
		{
			m_writeSem.wait();
			store(_frame);
			m_readSem.notify();
		}

		template<typename TFunc> void emplace_back(const TFunc& _fillFrame)
		{
			TFrame frame;
			_fillFrame(frame);
			push_back(frame);
		}

		TFrame pop_front()
		{
			m_readSem.wait();
			TFrame res;
			load(res);
			m_writeSem.notify();
			return res;
		}

		template<typename TFunc> void pop_front(const size_t _count, const TFunc& _readCallback)
		{
			m_readSem.wait(static_cast<uint32_t>(_count));

			TFrame frame;
			for (size_t i=0; i<_count; ++i)
			{
				load(frame);
				_readCallback(i, frame);
			}

			m_writeSem.notify(static_cast<uint32_t>(_count));
		}

	private:
		struct Free
		{
			size_t byteSize;
			void operator()(void* _p) const { freePages(_p, byteSize); }
		};
		template<typename T> using Buffer = std::unique_ptr<T[], Free>;

		template<typename T> static Buffer<T> allocate(const size_t _count)
		{
			auto* p = static_cast<T*>(allocatePages(_count * sizeof(T)));
			if(!p)
				throw std::bad_alloc();
			return Buffer<T>(p, Free{_count * sizeof(T)});
		}

		void store(const TFrame& _frame)
		{
			const auto w = m_writeCount.load(std::memory_order_relaxed);
			const auto i = w & (C-1);
			const auto size = _frame.size();

			if(size > m_preparedSlots)
				prepareSlots(size);

			m_sizes[i] = static_cast<uint8_t>(size);
			for(uint32_t s=0; s<size; ++s)
				m_slots[s * C + i] = _frame[s];

			// after the data has been written, otherwise the reader would read incomplete data
			m_writeCount.store(w + 1, std::memory_order_release);
		}

		void load(TFrame& _frame)
		{
			const auto r = m_readCount.load(std::memory_order_relaxed);
			const auto i = r & (C-1);
			const uint32_t size = m_sizes[i];

			_frame.resize(size);
			for(uint32_t s=0; s<size; ++s)
				_frame[s] = m_slots[s * C + i];

			m_readCount.store(r + 1, std::memory_order_release);
		}

		// The first frame of a size has the pages of its slots provided for the whole ring, which happens while a device
		// boots, so that no page fault is left for the audio that follows
		void prepareSlots(const uint32_t _count)
		{
			for(size_t i=m_preparedSlots * C; i<_count * C; i += 4096 / sizeof(Slot))
				const_cast<volatile typename Slot::value_type&>(m_slots[i][0]) = 0;
			m_preparedSlots = _count;
		}

		Buffer<uint8_t> m_sizes;
		Buffer<Slot> m_slots;
		uint32_t m_preparedSlots = 0;

		std::atomic<size_t> m_writeCount{0};
		std::atomic<size_t> m_readCount{0};

		SpscSemaphoreWithCount m_readSem;
		SpscSemaphoreWithCount m_writeSem;
	};
}
