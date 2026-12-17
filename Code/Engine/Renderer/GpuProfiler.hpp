#pragma once
#include <d3d12.h>
#include <string>
#include <vector>

// Per-pass GPU timing with D3D12 timestamp queries.
// The renderer waits for each frame to finish at the end of EndFrame, so results
// can be read back right after that wait; no multi-frame latency is needed.
class GpuProfiler
{
public:
	struct Zone
	{
		std::string m_name;
		double m_lastMs = 0.0;
		double m_avgMs = 0.0;     // exponential moving average, for display
		double m_sumMs = 0.0;     // accumulated while recording, for benchmark output
		int m_samples = 0;
		bool m_seenThisFrame = false;
	};

	void Startup(ID3D12Device* device, ID3D12CommandQueue* queue);
	void Shutdown();

	void BeginFrame();
	void Begin(ID3D12GraphicsCommandList* cmdList, char const* name);
	void End(ID3D12GraphicsCommandList* cmdList);
	void Resolve(ID3D12GraphicsCommandList* cmdList);
	void Collect();

	void SetRecording(bool recording) { m_recording = recording; }
	std::vector<Zone> const& GetZones() const { return m_zones; }

private:
	static constexpr int MAX_ZONES = 64;

	struct Pending
	{
		int m_zoneIndex;
		UINT m_beginQuery;
		UINT m_endQuery;
	};

	int FindOrAddZone(char const* name);

	ID3D12QueryHeap* m_queryHeap = nullptr;
	ID3D12Resource* m_readback = nullptr;
	double m_ticksToMs = 0.0;

	std::vector<Zone> m_zones;
	std::vector<Pending> m_pending;
	std::vector<int> m_openStack;
	UINT m_nextQuery = 0;
	bool m_recording = false;
};

struct GpuScope
{
	GpuScope(GpuProfiler* profiler, ID3D12GraphicsCommandList* cmdList, char const* name)
		: m_profiler(profiler), m_cmdList(cmdList)
	{
		if (m_profiler) m_profiler->Begin(m_cmdList, name);
	}
	~GpuScope()
	{
		if (m_profiler) m_profiler->End(m_cmdList);
	}
	GpuProfiler* m_profiler;
	ID3D12GraphicsCommandList* m_cmdList;
};
