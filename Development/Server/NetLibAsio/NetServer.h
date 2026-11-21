#pragma once

#include "../NetLibCommon/INetBase.h"
#include "../NetLibCommon/NetConfig.h"

namespace netlib
{

class IoContext;

// TCP listener, 세션을 관리한다.
class NetServer : public INetBase
{
public:
    explicit NetServer(IoContext* pIoContext);
    ~NetServer() override;

    NetServer(const NetServer&) = delete;
    NetServer& operator=(const NetServer&) = delete;

public:
    bool Initialize(const NetServerConfig& config);
    bool StartAccept();
    void StopAccept();
    void Shutdown();

    void SetEventHandler(INetEventHandler* handler);
    std::shared_ptr<ISession> FindSession(int64 sessionId);
    void RemoveSession(int64 sessionId);
    int32 GetSessionCount();

    INetEventHandler* GetEventHandler() override;
    PacketPool& GetPacketPool() override;
    int32 GetMaxPacketSize() const override;
    void OnSessionDisconnected(std::shared_ptr<ISession> spSession) override;
    void ScheduleAt(std::chrono::steady_clock::time_point deliverAt, std::function<void()> fn) override;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

using NetServerPtr = std::shared_ptr<NetServer>;
using NetServerWPtr = std::weak_ptr<NetServer>;
using NetServerUPtr = std::unique_ptr<NetServer>;

} // namespace netlib
