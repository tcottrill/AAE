#pragma once
#include "wav_writer.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

// Keeps file I/O off the Windows audio render threads.
class AsyncWavCapture {
public:
	bool active() const { return m_running.load(std::memory_order_acquire); }
	void enqueue(std::vector<int16_t> chunk)
	{
		{
			std::lock_guard<std::mutex> lock(m_qmutex);
			if (!active()) return;
			m_queue.push_back(std::move(chunk));
		}
		m_qcv.notify_one();
	}

	bool StartFile(const char* path, int rateHz)
	{
		if (!m_wav.open(path, rateHz)) return false;
		m_running.store(true, std::memory_order_release);
		m_writer = std::thread([this]() { WriterLoop(); });
		return true;
	}

	// Idempotent. Joins the writer thread and finalizes the file.
	void StopFile()
	{
		if (m_running.exchange(false, std::memory_order_acq_rel)) {
			m_qcv.notify_one();
			if (m_writer.joinable()) m_writer.join();
		}
		// Drain anything the writer missed between its last pass and join.
		std::deque<std::vector<int16_t>> rest;
		{
			std::lock_guard<std::mutex> lock(m_qmutex);
			rest.swap(m_queue);
		}
		for (const auto& chunk : rest)
			m_wav.write(chunk.data(), chunk.size() / 2);
		m_wav.close();
	}

private:
	std::mutex              m_qmutex;
	std::condition_variable m_qcv;
	std::deque<std::vector<int16_t>> m_queue;
	std::atomic<bool>       m_running{ false };
	std::thread             m_writer;
	WavWriter               m_wav;

	void WriterLoop()
	{
		std::unique_lock<std::mutex> lock(m_qmutex);
		while (m_running.load(std::memory_order_acquire)) {
			m_qcv.wait_for(lock, std::chrono::milliseconds(100));
			std::deque<std::vector<int16_t>> batch;
			batch.swap(m_queue);
			lock.unlock();
			for (const auto& chunk : batch)
				m_wav.write(chunk.data(), chunk.size() / 2);
			m_wav.flush();
			lock.lock();
		}
	}
};
