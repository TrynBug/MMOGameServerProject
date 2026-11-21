#pragma once

#include "../NetLibCommon/INetBase.h"
#include "../NetLibCommon/NetConfig.h"

namespace netlib
{

class IoContext;

class NetClient : public INetBase
{
public:
    explicit NetClient(IoContext* pIoContext);
    ~NetClient() override;

    NetClient(const NetClient&) = delete;
    NetClient& operator=(const NetClient&) = delete;

public:
    bool Initialize(const NetClientConfig& config);

    void Shutdown();

    void SetEventHandler(INetEventHandler* handler);

    // 연겨 시도. 연결 성공 완료통지는 OnConnect로 온다.
    bool Connect(const std::string& ip, uint16 port);
    void Disconnect();

    std::shared_ptr<ISession> GetSession();
    bool IsConnected();

    INetEventHandler* GetEventHandler() override;
    PacketPool& GetPacketPool() override;
    int32 GetMaxPacketSize() const override;
    void OnSessionDisconnected(std::shared_ptr<ISession> spSession) override;
    void ScheduleAt(std::chrono::steady_clock::time_point deliverAt, std::function<void()> fn) override;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

using NetClientPtr = std::shared_ptr<NetClient>;
using NetClientWPtr = std::weak_ptr<NetClient>;
using NetClientUPtr = std::unique_ptr<NetClient>;

} // namespace netlib
