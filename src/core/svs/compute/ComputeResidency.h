#ifndef SVSC_COMPUTE_RESIDENCY_H
#define SVSC_COMPUTE_RESIDENCY_H

#include <condition_variable>
#include <map>
#include <set>
#include <thread>

#include "ComputeTransport.h"

namespace svsc {
// One policy and render lease count for every AI context loaded through this client.
class Residency
{
public:
	static Residency& instance()
	{
		static Residency value;
		return value;
	}
	void contextOpened()
	{
		std::lock_guard<std::mutex> lifecycle(m_lifecycle);
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_contexts++ == 0)
		{
			m_stopping = false;
			m_thread = std::thread([this] { monitor(); });
		}
	}
	void contextClosed()
	{
		std::lock_guard<std::mutex> lifecycle(m_lifecycle);
		bool stop = false;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			stop = --m_contexts == 0;
			if (stop)
			{
				m_stopping = true;
				m_projectPending = false;
				m_pendingVoices.clear();
				m_wake.notify_all();
			}
		}
		if (stop && m_thread.joinable())
		{
			m_thread.join();
		}
	}
	void add(const std::shared_ptr<Worker>& worker)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_workers.erase(
			std::remove_if(m_workers.begin(), m_workers.end(), [](const auto& item) { return item.expired(); }),
			m_workers.end());
		m_workers.push_back(worker);
		m_idleSince = std::chrono::steady_clock::now();
		m_armed = true;
	}
	void configure(const std::string& policy, uint32_t seconds)
	{
		if ((policy != "immediate" && policy != "idle" && policy != "resident") || seconds < 1 || seconds > 86400)
		{
			throw Error(SVSC_INVALID_ARGUMENT,
						"Memory policy must be immediate/idle/resident; idle seconds must be 1–86400");
		}
		std::unique_lock<std::mutex> lock(m_mutex);
		if (m_policy == policy && m_seconds == seconds)
		{
			return;
		}
		m_policy = policy;
		m_seconds = seconds;
		m_armed = true;
		if (!m_active && !m_trimming && m_policy == "immediate") { trim(lock); }
		m_wake.notify_all();
	}
	void releaseProjectGpu()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_projectPending = m_contexts || m_active;
		m_pendingVoices.clear();
		m_wake.notify_all();
	}
	void bind(const std::string& owner, bool retain)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (retain) { retainVoice(owner); }
		else
		{
			dropVoice(owner);
		}
	}
	void begin(bool outerRender = false, const std::string& owner = {})
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		// Nested session and run leases must still be able to finish the old render.
		m_wake.wait(lock, [&] {
			return !m_trimming && (!outerRender || !m_projectPending) && (owner.empty() || owner != m_retiringVoice);
		});
		if (!owner.empty()) { retainVoice(owner); }
		++m_active;
		m_armed = true;
	}
	void end(const std::string& owner = {})
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		if (!m_active)
		{
			throw Error(SVSC_INVALID_ARGUMENT, "Unbalanced compute render lease");
		}
		if (!owner.empty()) { dropVoice(owner); }
		if (--m_active == 0)
		{
			m_idleSince = std::chrono::steady_clock::now();
			if (!m_contexts) { m_projectPending = false; }
			if (m_policy == "immediate") { trim(lock); }
		}
		m_wake.notify_all();
	}
	Json status()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return {{"policy", m_policy}, {"idleSeconds", m_seconds}, {"activeRenders", m_active},
			{"gpuReleasePending",
				m_projectPending || m_trimming || !m_pendingVoices.empty() || !m_retiringVoice.empty()},
			{"releaseError", m_error}};
	}
	~Residency()
	{
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_stopping = true;
			m_wake.notify_all();
		}
		if (m_thread.joinable())
		{
			m_thread.join();
		}
	}

private:
	Residency() = default;
	void retainVoice(const std::string& owner)
	{
		++m_voices[owner];
		m_pendingVoices.erase(owner);
	}
	void dropVoice(const std::string& owner)
	{
		const auto found = m_voices.find(owner);
		if (found == m_voices.end()) { throw Error(SVSC_INVALID_ARGUMENT, "Unbalanced voice binding"); }
		if (--found->second == 0)
		{
			m_voices.erase(found);
			if (m_contexts && !m_projectPending)
			{
				m_pendingVoices.insert(owner);
				m_wake.notify_all();
			}
		}
	}
	void monitor()
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		while (!m_stopping)
		{
			if (!m_active && !m_trimming)
			{
				if (m_projectPending)
				{
					m_projectPending = false;
					trim(lock, true);
					continue;
				}
				if (m_armed && m_policy == "idle"
					&& std::chrono::steady_clock::now() - m_idleSince >= std::chrono::seconds(m_seconds))
				{
					trim(lock);
					continue;
				}
			}
			if (!m_trimming && !m_projectPending && !m_pendingVoices.empty())
			{
				m_retiringVoice = *m_pendingVoices.begin();
				m_pendingVoices.erase(m_pendingVoices.begin());
				trim(lock, true, m_retiringVoice);
				m_retiringVoice.clear();
				m_wake.notify_all();
				continue;
			}
			m_wake.wait_for(lock, std::chrono::milliseconds(250));
		}
	}
	void trim(std::unique_lock<std::mutex>& lock, bool gpuOnly = false, const std::string& owner = {})
	{
		const auto workers = m_workers;
		if (owner.empty()) { m_trimming = true; }
		if (!gpuOnly) { m_armed = false; }
		lock.unlock();
		std::string errorMessage;
		for (const auto& item : workers)
		{
			if (auto worker = item.lock();
				worker && !worker->lost.load() && (!gpuOnly || worker->backend == "directml"))
			{
				try
				{
					if (owner.empty()) { worker->request({{"op", "trim"}}, 30); }
					else
					{
						// Recheck a rebound singer after waiting for preceding work on this device.
						worker->releaseVoice(owner, [&] {
							std::lock_guard<std::mutex> guard(m_mutex);
							return !m_voices.count(owner) && !m_projectPending;
						});
					}
				}
				catch (const std::exception& error)
				{
					errorMessage = error.what();
				}
			}
		}
		lock.lock();
		m_error = std::move(errorMessage);
		if (owner.empty()) { m_trimming = false; }
		m_wake.notify_all();
	}
	std::mutex m_mutex;
	std::mutex m_lifecycle;
	std::condition_variable m_wake;
	std::vector<std::weak_ptr<Worker>> m_workers;
	std::map<std::string, uint32_t> m_voices;
	std::set<std::string> m_pendingVoices;
	std::string m_retiringVoice;
	std::string m_policy = "idle", m_error;
	uint32_t m_seconds = 60, m_active = 0;
	uint32_t m_contexts = 0;
	bool m_armed = false, m_stopping = false;
	bool m_trimming = false, m_projectPending = false;
	std::chrono::steady_clock::time_point m_idleSince = std::chrono::steady_clock::now();
	std::thread m_thread;
};
struct RenderLease
{
	RenderLease() { Residency::instance().begin(); }
	~RenderLease() { Residency::instance().end(); }
};
} // namespace svsc
#endif
