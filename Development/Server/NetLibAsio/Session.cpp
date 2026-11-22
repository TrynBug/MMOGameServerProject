#include "Session.h"
#include "../NetLibCommon/NetLibStats.h"
#include "../NetLibCommon/PacketPool.h"

#include <array>
#include <span>

namespace netlib
{

namespace
{

constexpr size_t MAX_SEND_BATCH_PACKETS = 64;

// 세션 종료 요청을 받았을 때 실제 close 까지 대기할 시간
constexpr std::chrono::seconds DISCONNECT_SEND_TIMEOUT = std::chrono::seconds(5);

} // namespace

Session::Session(asio::io_context& ioContext, 
    PacketPool& packetPool, 
    int32 maxPacketSize,
    int64 sessionId, 
    Tcp::socket socket, 
    const Tcp::endpoint& remote,
    int32 recvBufSize, 
    int32 recvPacketReserveSize,
    std::shared_ptr<std::atomic<INetEventHandler*>> spNetEventHandler, 
    std::function<void(int64)> onDisconnect)
    : m_pIoContext(&ioContext)
    , m_packetPool(packetPool)
    , m_maxPacketSize(maxPacketSize)
    , m_sessionId(sessionId)
    , m_ip(remote.address().to_string())
    , m_port(remote.port())
    , m_recvPacketReserveSize(recvPacketReserveSize)
    , m_socket(std::make_unique<Tcp::socket>(std::move(socket)))
    , m_spNetEventHandler(std::move(spNetEventHandler))
    , m_onDisconnect(std::move(onDisconnect))
{
    m_recvBuf.Initialize(recvBufSize);
    NetLibStats::Inc(StatCounter::SessionCreated);
}

Session::~Session()
{
    NetLibStats::Add(StatGauge::RecvBufferUsedBytes, -static_cast<int64>(m_recvBuf.GetUseSize()));
    NetLibStats::Inc(StatCounter::SessionDestroyed);
}

void Session::SetSocketOptions(Tcp::socket& socket, bool bUseNagle)
{
    ErrorCode error;
    socket.set_option(Tcp::no_delay(!bUseNagle), error);
    socket.set_option(asio::socket_base::linger(true, 0), error);
}

void Session::Start(bool bAccept)
{
    std::lock_guard lock(m_sessionMutex);
    if (!m_socket)
        return;

    m_bConnected.store(true);

    NetLibStats::Add(StatGauge::ActiveSessions, 1);

    // OnAccept 호출
    INetEventHandler* handler = m_spNetEventHandler->load();
    if (bAccept && handler && !handler->OnAccept(shared_from_this()))
    {
        Close();
        return;
    }

    if (!IsConnected())
        return;

    if (bAccept)
        NetLibStats::Inc(StatCounter::AcceptCount);

    // OnConnect 호출
    m_bAnnounced = true;
    if (handler)
        handler->OnConnect(shared_from_this());

    // recv 시작
    postRecv();
}

void Session::Send(const PacketPtr& spPacket)
{
    queueSend(spPacket, false);
}

void Session::SendAndDisconnect(const PacketPtr& spPacket)
{
    if (spPacket)
        queueSend(spPacket, true);
    else
        Disconnect();
}

void Session::queueSend(const PacketPtr& spPacket, bool bDisconnectAfterSend)
{
    if (!spPacket)
        return;

    std::lock_guard lock(m_postMutex);

    if (!IsConnected() || m_bDisconnectAfterSend)
        return;

    m_bDisconnectAfterSend = bDisconnectAfterSend;

    // send큐에 패킷 입력
    m_pendingSends.push_back(spPacket);

    // send큐가 비어 있다가 첫 패킷이 입력된 때만 send 작업을 등록한다.
    if (m_pendingSends.size() != 1)
        return;

    // send 작업 등록
    asio::post(*m_pIoContext, [self = shared_from_this()]()
    {
        // send 작업 직렬화를 위해 세션 lock을 잡음
        std::lock_guard sessionLock(self->m_sessionMutex);

        if (!self->IsConnected())
            return;

        bool bDisconnectAfterSend;
        {
            // send큐에서 패킷 꺼내기
            std::lock_guard postLock(self->m_postMutex);
            self->m_processingSends.swap(self->m_pendingSends);
            bDisconnectAfterSend = self->m_bDisconnectAfterSend;
        }

        if (bDisconnectAfterSend)
        {
            if (nullptr == self->m_disconnectTimer)
            {
                // bDisconnectAfterSend = true 이면 DISCONNECT_SEND_TIMEOUT초 뒤에 연결을 끊는다.
                self->m_disconnectTimer = std::make_unique<asio::steady_timer>(*self->m_pIoContext);
                self->m_disconnectTimer->expires_after(DISCONNECT_SEND_TIMEOUT);
                self->m_disconnectTimer->async_wait([self](const ErrorCode& error)
                    {
                        if (!error)
                            self->Close();
                    });
            }
        }

#ifdef NETLIB_ENABLE_PACKET_DELAY_TEST
        // 패킷 지연 테스트용. 테스트 중간에 지연 설정을 꺼도 대기중인 패킷 뒤에 붙여서 send 순서를 유지한다.
        if (self->m_sendDelayMs > 0 || self->m_bSendDelayPending)
        {
            for (PacketPtr& spPacket : self->m_processingSends)
                self->m_delayedSends.push_back(std::move(spPacket));

            self->m_processingSends.clear();

            if (!self->m_bSendDelayPending)
            {
                self->m_bSendDelayPending = true;
                if (!self->m_sendDelayTimer)
                    self->m_sendDelayTimer = std::make_unique<asio::steady_timer>(*self->m_pIoContext);

                self->m_sendDelayTimer->expires_after(std::chrono::milliseconds(self->m_sendDelayMs));
                self->m_sendDelayTimer->async_wait([self](const ErrorCode& error)
                {
                    std::lock_guard lock(self->m_sessionMutex);
                    if (error || !self->IsConnected())
                        return;

                    self->m_bSendDelayPending = false;
                    for (const PacketPtr& spPacket : self->m_delayedSends)
                        self->enqueueSend(spPacket);

                    self->m_delayedSends.clear();
                    self->startSend();
                });
            }
            return;
        }
#endif

        for (PacketPtr& spPacket : self->m_processingSends)
        {
            // send할 패킷 큐에 패킷 입력
            self->enqueueSend(spPacket);
        }

        // swap용 send큐 비우기
        self->m_processingSends.clear();

        // send 작업 등록
        self->startSend();
    });
}

void Session::Disconnect()
{
    std::lock_guard lock(m_postMutex);

    // 종료 대기 상태로 설정해서 추가적인 send를 막는다. 실제 종료는 워커가 수행한다.
    if (IsConnected() && !m_bDisconnectRequested.exchange(true))
    {
        asio::post(*m_pIoContext, [self = shared_from_this()]()
        {
            self->Close();
        });
    }
}

void Session::Close()
{
    std::lock_guard lock(m_sessionMutex);

    if (!m_socket)
        return;

    {
        std::lock_guard postLock(m_postMutex);

        if (m_bConnected.exchange(false))
            NetLibStats::Add(StatGauge::ActiveSessions, -1);

        m_pendingSends.clear();
    }

    ErrorCode error;
    m_socket->close(error);
    m_socket.reset();

    // 정상적으로 마지막 send가 끝났거나 먼저 연결이 끊겼으면 종료 타이머를 취소한다.
    m_disconnectTimer.reset();

#ifdef NETLIB_ENABLE_PACKET_DELAY_TEST
    // 패킷 지연 테스트를 취소한다.
    m_recvDelayTimer.reset();
    m_sendDelayTimer.reset();
    m_delayedSends.clear();
    m_bSendDelayPending = false;
#endif

    for (size_t i = m_sendQueueIndex; i < m_sendQueue.size(); ++i)
        NetLibStats::Add(StatGauge::SendQueueBytes, -m_sendQueue[i]->GetTotalSize());

    NetLibStats::Add(StatGauge::SendQueuePackets, -static_cast<int64>(m_sendQueue.size() - m_sendQueueIndex));

    m_sendQueue.clear();
    m_sendQueueIndex = 0;

    // send 진행중인 버퍼는 취소 완료 핸들러까지 유지한다.

    notifyDisconnect();
}

void Session::WaitForRecvCallback()
{
    std::unique_lock lock(m_sessionMutex);

    // OnRecv 콜백이 완료될 때까지 기다림.
    m_recvCallbackCv.wait(lock, [this]()
    {
        return m_recvCallbackThread == std::thread::id{} || m_recvCallbackThread == std::this_thread::get_id();
    });
}

// 연결끊김 콜백 호출해주기
void Session::notifyDisconnect()
{
    if (m_socket || m_bDisconnectNotified)
        return;

    // 다른 스레드가 OnRecv를 실행 중이면 연결끊김 콜백은 OnRecv 실행중인 워커가 호출해줌
    if (m_recvCallbackThread != std::thread::id{} && m_recvCallbackThread != std::this_thread::get_id())
        return;

    m_bDisconnectNotified = true;

    // OnConnect 단계에 진입했던 세션에만 OnDisconnect를 통지한다.
    if (m_bAnnounced)
    {
        if (INetEventHandler* handler = m_spNetEventHandler->load())
            handler->OnDisconnect(shared_from_this());
    }

    // 연결 끊겼을때 호출할 콜백
    m_onDisconnect(m_sessionId);
}

void Session::postRecv()
{
    if (!IsConnected())
        return;

    const int32 freeSize = m_recvBuf.GetFreeSize();
    if (freeSize <= 0)
    {
        NetLibStats::Inc(StatCounter::RecvBufferFull);
        logError("Recv buffer full");
        Close();
        return;
    }

    // 링버퍼의 write 가능 구간을 recv 버퍼로 구성한다.
    const int32 directSize = m_recvBuf.GetDirectFreeSize();
    const std::array buffers{
        asio::buffer(m_recvBuf.GetRear(), directSize),
        asio::buffer(m_recvBuf.GetBuffer(), freeSize - directSize)
    };

    NetLibStats::Inc(StatCounter::RecvPosted);

    // recv 등록
    m_socket->async_read_some(buffers, [self = shared_from_this()](const ErrorCode& error, size_t bytesTransferred)
    {
#ifdef NETLIB_ENABLE_PACKET_DELAY_TEST
        // 패킷 지연 테스트용.
        auto completeRecv = [self, error, bytesTransferred]()
        {
#endif
        std::unique_lock lock(self->m_sessionMutex);
        if (!self->IsConnected())
            return;

        if (error)
        {
            self->closeOnError(error, false);
            return;
        }

        NetLibStats::Inc(StatCounter::RecvCompleted);
        NetLibStats::Inc(StatCounter::RecvBytes, bytesTransferred);
        NetLibStats::Add(StatGauge::RecvBufferUsedBytes, static_cast<int64>(bytesTransferred));

        // 링버퍼 offset을 뒤로 밀기
        self->m_recvBuf.MoveRear(static_cast<int32>(bytesTransferred));

        // 수신 완료된 패킷을 m_recvPackets 에 모은다. 중간에 파싱 오류가 발생했을때는 지금까지 모은 정상 패킷을 처리한 뒤 오류를 처리한다.
        const char* parseError = nullptr;
        while (self->IsConnected() && self->m_recvBuf.GetUseSize() >= static_cast<int32>(sizeof(PacketHeader)))
        {
            PacketHeader header;
            self->m_recvBuf.Peek(reinterpret_cast<char*>(&header), sizeof(header));

            // 패킷 헤더의 size값 검사
            if (header.size < sizeof(PacketHeader) || header.size > self->m_maxPacketSize - self->m_recvPacketReserveSize)
            {
                NetLibStats::Inc(StatCounter::InvalidPacketHeader);
                parseError = "Invalid packet size";
                break;
            }

            // size 만큼 데이터가 수신되었는지 검사
            if (self->m_recvBuf.GetUseSize() < header.size)
                break;

            // 패킷 얻기. 패킷의 버퍼 크기는 Sidecar 공간을 추가로 확보해둔다.
            PacketPtr spPacket = self->m_packetPool.Alloc(static_cast<int32>(header.size) + self->m_recvPacketReserveSize);
            if (!spPacket)
            {
                parseError = "PacketPool alloc failed";
                break;
            }

            // 패킷에 수신된 데이터 복사
            self->m_recvBuf.Dequeue(reinterpret_cast<char*>(spPacket->GetRawBuffer()), header.size);

            NetLibStats::Add(StatGauge::RecvBufferUsedBytes, -static_cast<int64>(header.size));
            NetLibStats::Inc(StatCounter::RecvPackets);

            // 패킷 모아두기
            self->m_recvPackets.push_back(std::move(spPacket));
        }

        // 수신한 패킷들을 OnRecv로 전달한다.
        INetEventHandler* handler = self->m_spNetEventHandler->load();
        if (handler && !self->m_recvPackets.empty())
        {
            self->m_recvCallbackThread = std::this_thread::get_id();

            // 세션lock 해제 후 OnRecv
            lock.unlock();
            for (const PacketPtr& spPacket : self->m_recvPackets)
            {
                if (!self->IsConnected())
                    break;

                handler->OnRecv(self, spPacket);
            }
            lock.lock();

            self->m_recvCallbackThread = {};
        }

        self->m_recvPackets.clear();

        // 연결이 끊긴경우 연결끊김 알림
        if (!self->m_socket)
        {
            self->notifyDisconnect();
            self->m_recvCallbackCv.notify_all();
            return;
        }

        // 파싱 오류 발생 시 연결 끊기
        if (parseError && self->IsConnected())
        {
            self->logError(parseError);
            self->Close();
            return;
        }

        // recv 다시 등록
        self->postRecv();
#ifdef NETLIB_ENABLE_PACKET_DELAY_TEST
        };

        {
            std::lock_guard lock(self->m_sessionMutex);
            if (!self->IsConnected())
                return;

            // 정상적인 recv 패킷만 지연시킨다. 다음 recv는 completeRecv가 끝난 뒤 등록하므로 recv 순서가 유지된다.
            if (!error && self->m_recvDelayMs > 0)
            {
                if (!self->m_recvDelayTimer)
                    self->m_recvDelayTimer = std::make_unique<asio::steady_timer>(*self->m_pIoContext);

                self->m_recvDelayTimer->expires_after(std::chrono::milliseconds(self->m_recvDelayMs));
                self->m_recvDelayTimer->async_wait([self, completeRecv = std::move(completeRecv)](const ErrorCode& timerError)
                {
                    if (!timerError)
                        completeRecv();
                });
                return;
            }
        }

        // 외부 락 없이 호출해야 completeRecv 안에서 OnRecv를 실행할 때 세션 락을 완전히 풀 수 있다.
        completeRecv();
#endif
    });
}

void Session::enqueueSend(const PacketPtr& spPacket)
{
    NetLibStats::Add(StatGauge::SendQueuePackets, 1);
    NetLibStats::Add(StatGauge::SendQueueBytes, spPacket->GetTotalSize());
    m_sendQueue.push_back(spPacket);
}

void Session::startSend()
{
    if (!IsConnected())
        return;

    // 세션마다 한번에 하나의 send 작업만 진행되도로 한다.
    if (!m_sendingPackets.empty())
        return;

    if (m_sendQueueIndex == m_sendQueue.size())
    {
#ifdef NETLIB_ENABLE_PACKET_DELAY_TEST
        // 마지막 send 패킷이 지연 배치에 남아 있으면 타이머 만료 후 send할 때까지 종료하지 않는다.
        if (m_bSendDelayPending)
            return;
#endif

        // 마지막 패킷까지 send가 모두 완료되었으면 close한다.
        if (m_disconnectTimer)
        {
            // send가 모두 완료된 뒤 close할 수 있도록 linger 옵션을 해제하고 graceful shutdown 한다.
            ErrorCode error;
            m_socket->set_option(asio::socket_base::linger(false, 0), error);
            m_socket->shutdown(Tcp::socket::shutdown_send, error);
            Close();
        }
        return;
    }

    // send큐에서 패킷 꺼내기
    while (m_sendQueueIndex < m_sendQueue.size() && m_sendingPackets.size() < MAX_SEND_BATCH_PACKETS)
    {
        PacketPtr spPacket = std::move(m_sendQueue[m_sendQueueIndex]);
        m_sendQueueIndex++;

        const int64 bytes = spPacket->GetTotalSize();

        NetLibStats::Add(StatGauge::SendQueuePackets, -1);
        NetLibStats::Add(StatGauge::SendQueueBytes, -bytes);
        NetLibStats::Add(StatGauge::SendInFlightPackets, 1);
        NetLibStats::Add(StatGauge::SendInFlightBytes, bytes);

        m_sendingPackets.push_back(std::move(spPacket));
    }

    if (m_sendQueueIndex == m_sendQueue.size())
    {
        m_sendQueue.clear();
        m_sendQueueIndex = 0;
    }
    else if (m_sendQueue.size() > (MAX_SEND_BATCH_PACKETS * 3)
        && m_sendQueueIndex >= m_sendQueue.size() - m_sendQueueIndex)
    {
        // 소비한 패킷수가 size의 절반 이상이면 남은 패킷을 앞으로 옮겨 size가 계속 늘어나는 것을 막는다.
        m_sendQueue.erase(m_sendQueue.begin(),
            m_sendQueue.begin() + static_cast<std::vector<PacketPtr>::difference_type>(m_sendQueueIndex));
        m_sendQueueIndex = 0;
    }

    // send 작업 등록
    postSend();
}

void Session::postSend()
{
    m_sendBuffers.clear();
    m_sendBuffers.reserve(m_sendingPackets.size());

    size_t skip = m_sendOffset; // send할 전체 데이터에서 skip해야할 바이트 수
    size_t remaining = 0;       // send해야할 총 바이트 수
    for (const PacketPtr& spPacket : m_sendingPackets)
    {
        const size_t size = spPacket->GetTotalSize();
        if (skip >= size)
        {
            // skip 해야할 바이트가 있으면 skip이 모두 소모될 때까지 패킷을 그냥 넘긴다.
            skip -= size;
            continue;
        }

        // async_write_some 에 전달할 패킷 버퍼 리스트 만들기
        m_sendBuffers.push_back(asio::buffer(spPacket->GetRawBuffer() + skip, size - skip));

        remaining += size - skip;
        skip = 0;
    }

    NetLibStats::Inc(StatCounter::SendPosted);
    const std::span<const asio::const_buffer> bufferSequence{ m_sendBuffers };
    m_socket->async_write_some(bufferSequence, [self = shared_from_this(), remaining](const ErrorCode& error, size_t bytesTransferred)
    {
        std::lock_guard lock(self->m_sessionMutex);

        if (!self->IsConnected() || error)
        {
            self->clearSendingPackets();

            if (error && self->IsConnected())
                self->closeOnError(error, true);

            return;
        }

        NetLibStats::Inc(StatCounter::SendCompleted);
        NetLibStats::Inc(StatCounter::SendBytes, bytesTransferred);

        if (bytesTransferred < remaining)
        {
            self->m_sendOffset += bytesTransferred;
            self->postSend();
            return;
        }

        NetLibStats::Inc(StatCounter::SendPackets, self->m_sendingPackets.size());

        // m_sendingPackets 초기화
        self->clearSendingPackets();

        // send 다시 시작
        self->startSend();
    });
}

void Session::clearSendingPackets()
{
    for (const PacketPtr& spPacket : m_sendingPackets)
    {
        NetLibStats::Add(StatGauge::SendInFlightBytes, -spPacket->GetTotalSize());
    }

    NetLibStats::Add(StatGauge::SendInFlightPackets, -static_cast<int64>(m_sendingPackets.size()));

    m_sendBuffers.clear();
    m_sendingPackets.clear();
    m_sendOffset = 0;
}

// 패킷 지연 테스트용. 지연 시간을 설정한다.
void Session::SetSimulatedDelay(int32 recvMs, int32 sendMs)
{
#ifdef NETLIB_ENABLE_PACKET_DELAY_TEST
    std::lock_guard lock(m_sessionMutex);
    m_recvDelayMs = recvMs > 0 ? recvMs : 0;
    m_sendDelayMs = sendMs > 0 ? sendMs : 0;
#endif
}

bool Session::isKnownError(const ErrorCode& error)
{
    return error == asio::error::connection_reset ||
        error == asio::error::connection_aborted ||
        error == asio::error::broken_pipe ||
        error == asio::error::not_connected ||
        error == asio::error::operation_aborted ||
        error == asio::error::eof;
}

void Session::closeOnError(const ErrorCode& error, bool bSend)
{
    if (!bSend && error == asio::error::eof)
    {
        NetLibStats::Inc(StatCounter::GracefulDisconnect);

        std::lock_guard lock(m_postMutex);
        if (m_bDisconnectAfterSend)
            return;
    }
    else
    {
        NetLibStats::Inc(StatCounter::AbnormalDisconnect);

        const bool bKnown = isKnownError(error);
        
        if (bSend)
            NetLibStats::Inc(bKnown ? StatCounter::SendKnownFailed : StatCounter::SendUnknownFailed);
        else
            NetLibStats::Inc(bKnown ? StatCounter::RecvKnownFailed : StatCounter::RecvUnknownFailed);

        if (!bKnown)
            logError(std::string(bSend ? "Send failed: " : "Recv failed: ") + error.message());
    }

    Close();
}

void Session::logError(const std::string& message)
{
    if (INetEventHandler* handler = m_spNetEventHandler->load())
        handler->OnLog(LogLevel::Error, shared_from_this(), message);
}

} // namespace netlib
