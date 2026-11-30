#include "hooks.h"
#include "gamedata.h"
#include "reencode.h"

#include <cstdint>
#include <cstdio>
#include <optional>

#include <eiface.h>
#include <iclient.h>
#include <inetmsghandler.h>
#include <iserver.h>
#include <khook.hpp>
#include <safetyhook.hpp>

IServer *g_pServer;
IServerGameClients *g_pServerGameClients;

class CBaseClient;
class CClientFrame;
class bf_write;

namespace safeproxy {

namespace {

std::optional<KHook::Function<void, int, CGameClient **, CFrameSnapshot *>> s_ComputeClientPacksHook;
std::optional<KHook::Member<IServer, void, CBaseClient *, CClientFrame *, CClientFrame *, bf_write *>> s_WriteDeltaEntitiesHook;
std::optional<KHook::Virtual<IServerGameClients, int, edict_t *, int &>> s_GetReplayDelayHook;
std::optional<KHook::Virtual<IClientMessageHandler, bool, CLC_BaselineAck *>> s_BaselineAckHook;
safetyhook::InlineHook s_GetPackedEntityHook;

uint8_t *BaseClientOf(IClientMessageHandler *handler)
{
	return reinterpret_cast<uint8_t *>(handler) - kBaseClientMessageHandlerOffset;
}

int BaselineUpdateTick(const uint8_t *base)
{
	return *reinterpret_cast<const int *>(base + g_Offsets.CBaseClient_m_nBaselineUpdateTick);
}

// Acks are processed between sends, never during one.
int s_ackedUpdateTick = -1;

KHook::Return<bool> Hook_ProcessBaselineAck(IClientMessageHandler *handler, CLC_BaselineAck *msg)
{
	s_ackedUpdateTick = BaselineUpdateTick(BaseClientOf(handler));
	return {KHook::Action::Ignore};
}

KHook::Return<bool> Hook_ProcessBaselineAck_Post(IClientMessageHandler *handler, CLC_BaselineAck *msg)
{
	if (s_ackedUpdateTick < 0)
		return {KHook::Action::Ignore};

	uint8_t *base = BaseClientOf(handler);
	IClient *iclient = reinterpret_cast<IClient *>(base + kBaseClientIClientOffset);
	const uint32_t *baselines_sent = reinterpret_cast<const uint32_t *>(base + g_Offsets.CBaseClient_m_BaselinesSent);
	// Only an accepted ack clears m_nBaselineUpdateTick inside the call.
	if (BaselineUpdateTick(base) < 0)
		OnBaselineAccepted(iclient->GetPlayerSlot(), s_ackedUpdateTick, baselines_sent);
	// A failed ack can leave part of the update in the engine's baseline.
	else if (KHook::WasOriginalFunctionSkipped() || !KHook::GetOriginalReturn<bool>())
		OnBaselineAckFailed(iclient->GetPlayerSlot(), baselines_sent);
	return {KHook::Action::Ignore};
}

KHook::Return<void> Hook_SV_ComputeClientPacks(int clientCount, CGameClient **clients, CFrameSnapshot *snapshot)
{
	// The L4D games have no IVEngineServer::GetIServer, and every client passed here belongs to the game server.
	if (!g_pServer && clientCount > 0)
		g_pServer = reinterpret_cast<IClient *>(reinterpret_cast<uint8_t *>(clients[0]) + kBaseClientIClientOffset)->GetServer();

	// Every CGameClient shares the hooked vtable. Packing runs before this frame's sends, so the hook is in place before any baseline update.
	if (clientCount > 0 && !s_BaselineAckHook->IsActive())
		s_BaselineAckHook->AddGlobal(reinterpret_cast<IClientMessageHandler *>(reinterpret_cast<uint8_t *>(clients[0]) + kBaseClientMessageHandlerOffset));

	PreComputePacks(clientCount);
	return {KHook::Action::Ignore};
}

KHook::Return<void> Hook_SV_ComputeClientPacks_Post(int clientCount, CGameClient **clients, CFrameSnapshot *snapshot)
{
	PostComputePacks(clientCount, clients, snapshot);
	return {KHook::Action::Ignore};
}

class GetPackedEntityDetour
{
public:
	PackedEntity *Detour(CFrameSnapshot *snapshot, int entity)
	{
		PackedEntity *original = s_GetPackedEntityHook.unsafe_thiscall<PackedEntity *>(this, snapshot, entity);
		return OnGetPackedEntity(snapshot, entity, original);
	}
};

// sv_parallel_sendsnapshot runs WriteDeltaEntities on several threads.
thread_local int t_deltaSlot;
thread_local int t_baselineTickBefore;

KHook::Return<void> Hook_WriteDeltaEntities(IServer *server, CBaseClient *client, CClientFrame *to, CClientFrame *from, bf_write *pBuf)
{
	// CHLTVServer and CReplayServer inherit this function, and their clients' slots overlap the game server's.
	if (server != g_pServer)
		return {KHook::Action::Ignore};

	uint8_t *base = reinterpret_cast<uint8_t *>(client);
	IClient *iclient = reinterpret_cast<IClient *>(base + kBaseClientIClientOffset);
	// SourceTV and Replay demo writers call this with their bot. Demos keep the real state.
	t_deltaSlot = iclient->IsFakeClient() ? -1 : iclient->GetPlayerSlot();
	t_baselineTickBefore = BaselineUpdateTick(base);

	PreWriteDelta(t_deltaSlot, *reinterpret_cast<void **>(base + g_Offsets.CBaseClient_m_pBaseline));
	return {KHook::Action::Ignore};
}

KHook::Return<void> Hook_WriteDeltaEntities_Post(IServer *server, CBaseClient *client, CClientFrame *to, CClientFrame *from, bf_write *pBuf)
{
	if (server != g_pServer)
		return {KHook::Action::Ignore};

	PreWriteDelta(-1, nullptr);

	uint8_t *base = reinterpret_cast<uint8_t *>(client);
	const int baseline_update_tick = BaselineUpdateTick(base);
	// The call sets m_nBaselineUpdateTick when it sends a baseline update.
	if (t_deltaSlot >= 0 && t_baselineTickBefore < 0 && baseline_update_tick >= 0)
		OnBaselineUpdateSent(t_deltaSlot, baseline_update_tick, reinterpret_cast<const uint32_t *>(base + g_Offsets.CBaseClient_m_BaselinesSent));
	return {KHook::Action::Ignore};
}

// A client disconnected mid-snapshot has a null edict, which the game reads as the world.
KHook::Return<int> Hook_GetReplayDelay(IServerGameClients *gameclients, edict_t *player, int &entity)
{
	if (!player)
		return {KHook::Action::Supersede, 0};
	return {KHook::Action::Ignore};
}

bool IsDetoured(void *target)
{
	return KHook::FindOriginal(target) != target;
}

} // anonymous namespace

PackedEntity *EngineGetPackedEntity(CFrameSnapshot *snapshot, int entity)
{
	// The engine's GetPackedEntity never reads its this pointer.
	return s_GetPackedEntityHook.unsafe_thiscall<PackedEntity *>(static_cast<void *>(nullptr), snapshot, entity);
}

bool InstallHooks(char *error, size_t maxlen)
{
	const int baseline_ack_index = KHook::GetVtableIndex(&IClientMessageHandler::ProcessBaselineAck);
	if (baseline_ack_index < 0)
	{
		snprintf(error, maxlen, "Could not hook IClientMessageHandler::ProcessBaselineAck");
		return false;
	}
	s_BaselineAckHook.emplace(baseline_ack_index, &Hook_ProcessBaselineAck, &Hook_ProcessBaselineAck_Post);

	s_ComputeClientPacksHook.emplace(&Hook_SV_ComputeClientPacks, &Hook_SV_ComputeClientPacks_Post);
	s_ComputeClientPacksHook->Configure(g_Offsets.SV_ComputeClientPacks);
	if (!IsDetoured(g_Offsets.SV_ComputeClientPacks))
	{
		snprintf(error, maxlen, "Could not create SV_ComputeClientPacks detour");
		return false;
	}

	auto packed_entity_hook = safetyhook::InlineHook::create(g_Offsets.CFrameSnapshotManager_GetPackedEntity, KHook::ExtractMFP(&GetPackedEntityDetour::Detour));
	if (!packed_entity_hook)
	{
		snprintf(error, maxlen, "Could not create CFrameSnapshotManager::GetPackedEntity detour");
		return false;
	}
	s_GetPackedEntityHook = std::move(*packed_entity_hook);

	s_WriteDeltaEntitiesHook.emplace(g_Offsets.CBaseServer_WriteDeltaEntities, &Hook_WriteDeltaEntities, &Hook_WriteDeltaEntities_Post);
	if (!IsDetoured(g_Offsets.CBaseServer_WriteDeltaEntities))
	{
		snprintf(error, maxlen, "Could not create CBaseServer::WriteDeltaEntities detour");
		return false;
	}

	const int replay_delay_index = KHook::GetVtableIndex(&IServerGameClients::GetReplayDelay);
	if (replay_delay_index < 0)
	{
		snprintf(error, maxlen, "Could not hook IServerGameClients::GetReplayDelay");
		return false;
	}
	s_GetReplayDelayHook.emplace(replay_delay_index, &Hook_GetReplayDelay, nullptr);
	s_GetReplayDelayHook->Add(g_pServerGameClients);
	return true;
}

void UnloadHooks()
{
	s_BaselineAckHook.reset();
	s_GetReplayDelayHook.reset();
	s_WriteDeltaEntitiesHook.reset();
	s_GetPackedEntityHook.reset();
	s_ComputeClientPacksHook.reset();
}

} // namespace safeproxy
