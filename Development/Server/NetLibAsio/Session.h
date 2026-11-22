#pragma once

#include "../NetLibCommon/NetDefine.h"
#include "../NetLibCommon/INetEventHandler.h"
#include "../NetLibCommon/RingBuffer.h"

#include <boost/asio.hpp>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace netlib
{

namespace asio = boost::asio;
using Tcp = asio::ip::tcp;
using ErrorCode = boost::system::error_code;

class PacketPool;

// TCP 세션
class Session : public ISession, public std::enable_shared_from_this<Session>
{
public:
    Session(asio::io_context& ioContext,
            PacketPool& packetPool, 
            int32 maxPacketSize,
            int64 sessionId, 
            Tcp::socket socket, 
            const Tcp::endpoint& remote,
            int32 recvBufSize, 
            int32 recvPacketReserveSize,
            std::shared_ptr<std::atomic<INetEventHandler*>> spNetEventHandler, 
            std::function<void(int64)> onDisconnect);

    ~Session() override;

public:
    void Send(const PacketPtr& spPacket) override;
    void Disconnect() override;
    void SendAndDisconnect(const PacketPtr& spPacket) override;

    int64 GetId() const override { return m_sessionId; }
    std::string GetIP() const override { return m_ip; }
    uint16 GetPort() const override { return m_port; }
    bool IsConnected() const override { return m_bConnected.load() && !m_bDisconnectRequested.load(); }

    void SetUserData(std::shared_ptr<void> spData) override { m_spUserData.store(std::move(spData)); }
    std::shared_ptr<void> GetUserData() const override { return m_spUserData.load(); }

    // 패킷 지연 테스트용. NETLIB_ENABLE_PACKET_DELAY_TEST가 정의된 빌드에서만 동작한다.
    void SetSimulatedDelay(int32 recvMs, int32 sendMs) override;

    void Start(bool bAccept);

    void Close();
    // 최종 Shutdown에서 모든 세션을 Close한 뒤, 네트워크 이벤트 핸들러를 제거하기 전에 호출한다.
    void WaitForRecvCallback();

    static void SetSocketOptions(Tcp::socket& socket, bool bUseNagle);

private:
    void postRecv();
    void notifyDisconnect();
    void queueSend(const PacketPtr& spPacket, bool bDisconnectAfterSend);
    void enqueueSend(const PacketPtr& spPacket);
    void startSend();
    void postSend();

    void clearSendingPackets();

    bool isKnownError(const ErrorCode& error);
    void closeOnError(const ErrorCode& error, bool bSend);
    void logError(const std::string& message);


private:
    asio::io_context* m_pIoContext;       // IoContext
    PacketPool& m_packetPool;             // 패킷 풀
    const int32 m_maxPacketSize;          // 최대 패킷 크기
    const int64 m_sessionId;              // 세션ID
    const std::string m_ip;               // IP
    const uint16 m_port;                  // 포트
    const int32 m_recvPacketReserveSize;  // Sidecar 추가 등을 위해 패킷 버퍼에 추가로 확보할 여유 공간

    std::shared_ptr<std::atomic<INetEventHandler*>> m_spNetEventHandler; // 네트워크 이벤트 핸들러
    std::function<void(int64)> m_onDisconnect;    // 연결 끊겼을때 호출할 콜백
    std::atomic<bool> m_bConnected{ false };      // 연결됨 여부
    std::atomic<bool> m_bDisconnectRequested{ false }; // disconnect 요청 받음 여부

    std::atomic<std::shared_ptr<void>> m_spUserData;   // 세션별 커스텀 데이터(사용자가 등록함)


    std::mutex m_postMutex;                   // send 큐 보호. 락 순서: m_sessionMutex -> m_postMutex
    std::vector<PacketPtr> m_pendingSends;    // send 큐
    bool m_bDisconnectAfterSend = false;      // 마지막 send 요청을 받은 뒤 추가 send 요청을 차단한다.


    std::recursive_mutex m_sessionMutex;    // 소켓, 송수신 큐, 종료 상태 보호. 락 순서: m_sessionMutex -> m_postMutex

    std::vector<PacketPtr> m_processingSends;       // send 큐 swap용 큐
    std::unique_ptr<Tcp::socket> m_socket;          // 소켓
    RingBuffer m_recvBuf;                           // recv 버퍼
    std::vector<PacketPtr> m_recvPackets;           // OnRecv 콜백을 호출할 패킷 리스트
    std::thread::id m_recvCallbackThread;           // OnRecv 실행중인 스레드. 기본값이면 실행 중인 콜백이 없다는 의미.
    std::condition_variable_any m_recvCallbackCv;   // OnRecv 콜백이 완료될때까지 기다릴때 사용하는 CV. Shutdown에서 사용함
    std::vector<PacketPtr> m_sendQueue;             // send할 패킷큐. 워커가 m_sendQueueIndex 위치 패킷부터 소비한다.
    size_t m_sendQueueIndex = 0;                    // 다음 send 배치에 넣을 패킷의 인덱스
    std::vector<PacketPtr> m_sendingPackets;        // send 중인 패킷 리스트
    std::vector<asio::const_buffer> m_sendBuffers;  // async_write_some에 넘긴 span이 참조하는 버퍼 목록 보관용 리스트
    size_t m_sendOffset = 0;                        // 현재 send 배치에서 지금까지 send한 바이트 수

    std::unique_ptr<asio::steady_timer> m_disconnectTimer; // close 대기를 기다릴때 사용하는 타이머

#ifdef NETLIB_ENABLE_PACKET_DELAY_TEST
    // 패킷 지연 테스트 전용. 모든 멤버는 m_sessionMutex로 보호하며, 일반 빌드에는 포함하지 않는다.
    int32 m_recvDelayMs = 0;
    int32 m_sendDelayMs = 0;
    std::unique_ptr<asio::steady_timer> m_recvDelayTimer; // recv를 지연시킬때 사용하는 타이머
    std::unique_ptr<asio::steady_timer> m_sendDelayTimer; // send를 지연시킬때 사용하는 타이머
    std::vector<PacketPtr> m_delayedSends;                // 타이머가 기다리는 동안 들어온 send 패킷
    bool m_bSendDelayPending = false;                     // 이미 send 지연 타이머가 대기 중인지 여부
#endif

    bool m_bDisconnectNotified = false;           // 연결끊김 콜백 실행했는지 여부
    bool m_bAnnounced = false;   // OnConnect 단계까지 진행한 세션에 OnDisconnect를 전달하기 위한 플래그
};

using SessionPtr = std::shared_ptr<Session>;

} // namespace netlib
