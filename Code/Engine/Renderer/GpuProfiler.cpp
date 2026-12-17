#include "Engine/Renderer/GpuProfiler.hpp"
#include "Engine/Core/ErrorWarningAssert.hpp"
#include "ThirdParty/d3dx12/d3dx12.h"

void GpuProfiler::Startup(ID3D12Device* device, ID3D12CommandQueue* queue)
{
	D3D12_QUERY_HEAP_DESC heapDesc = {};
	heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
	heapDesc.Count = MAX_ZONES * 2;
	HRESULT hr = device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_queryHeap));
	GUARANTEE_OR_DIE(SUCCEEDED(hr), "GpuProfiler: CreateQueryHeap failed");

	CD3DX12_HEAP_PROPERTIES readbackHeap(D3D12_HEAP_TYPE_READBACK);
	CD3DX12_RESOURCE_DESC bufferDesc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(UINT64) * MAX_ZONES * 2);
	hr = device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_readback));
	GUARANTEE_OR_DIE(SUCCEEDED(hr), "GpuProfiler: readback buffer creation failed");
	m_readback->SetName(L"GpuProfiler_Readback");

	UINT64 frequency = 0;
	queue->GetTimestampFrequency(&frequency);
	m_ticksToMs = frequency ? 1000.0 / (double)frequency : 0.0;
}

void GpuProfiler::Shutdown()
{
	if (m_queryHeap) { m_queryHeap->Release(); m_queryHeap = nullptr; }
	if (m_readback) { m_readback->Release(); m_readback = nullptr; }
}

void GpuProfiler::BeginFrame()
{
	m_pending.clear();
	m_openStack.clear();
	m_nextQuery = 0;
}

int GpuProfiler::FindOrAddZone(char const* name)
{
	for (int i = 0; i < (int)m_zones.size(); ++i)
	{
		if (m_zones[i].m_name == name)
			return i;
	}
	Zone zone;
	zone.m_name = name;
	m_zones.push_back(zone);
	return (int)m_zones.size() - 1;
}

void GpuProfiler::Begin(ID3D12GraphicsCommandList* cmdList, char const* name)
{
	if (!m_queryHeap || m_nextQuery + 2 > MAX_ZONES * 2)
	{
		m_openStack.push_back(-1);
		return;
	}
	Pending pending;
	pending.m_zoneIndex = FindOrAddZone(name);
	pending.m_beginQuery = m_nextQuery++;
	pending.m_endQuery = m_nextQuery++;
	cmdList->EndQuery(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, pending.m_beginQuery);
	m_pending.push_back(pending);
	m_openStack.push_back((int)m_pending.size() - 1);
}

void GpuProfiler::End(ID3D12GraphicsCommandList* cmdList)
{
	if (m_openStack.empty())
		return;
	int pendingIndex = m_openStack.back();
	m_openStack.pop_back();
	if (pendingIndex < 0)
		return;
	cmdList->EndQuery(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, m_pending[pendingIndex].m_endQuery);
}

void GpuProfiler::Resolve(ID3D12GraphicsCommandList* cmdList)
{
	if (m_nextQuery == 0)
		return;
	cmdList->ResolveQueryData(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, m_nextQuery, m_readback, 0);
}

void GpuProfiler::Collect()
{
	if (m_nextQuery == 0)
		return;

	D3D12_RANGE readRange = { 0, sizeof(UINT64) * m_nextQuery };
	UINT64* ticks = nullptr;
	if (FAILED(m_readback->Map(0, &readRange, reinterpret_cast<void**>(&ticks))))
		return;

	for (Zone& zone : m_zones)
		zone.m_seenThisFrame = false;

	// A zone name can be opened more than once per frame; sum its intervals.
	std::vector<double> frameMs(m_zones.size(), 0.0);
	for (Pending const& pending : m_pending)
	{
		UINT64 begin = ticks[pending.m_beginQuery];
		UINT64 end = ticks[pending.m_endQuery];
		if (end > begin)
			frameMs[pending.m_zoneIndex] += (double)(end - begin) * m_ticksToMs;
		m_zones[pending.m_zoneIndex].m_seenThisFrame = true;
	}

	D3D12_RANGE noWrite = { 0, 0 };
	m_readback->Unmap(0, &noWrite);

	for (int i = 0; i < (int)m_zones.size(); ++i)
	{
		Zone& zone = m_zones[i];
		if (!zone.m_seenThisFrame)
			continue;
		zone.m_lastMs = frameMs[i];
		zone.m_avgMs = zone.m_avgMs == 0.0 ? frameMs[i] : zone.m_avgMs * 0.95 + frameMs[i] * 0.05;
		if (m_recording)
		{
			zone.m_sumMs += frameMs[i];
			zone.m_samples++;
		}
	}
}
