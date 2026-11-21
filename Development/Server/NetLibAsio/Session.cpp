#include "Session.h"
#include "../NetLibCommon/NetLibStats.h"
#include "../NetLibCommon/PacketPool.h"

#include <algorithm>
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

        // 패킷 지연 테스트 중인지 여부
        const int32 delayMs = self->m_sendDelayMs.load();
        const bool bDelaySend = delayMs > 0 || (self->m_delayedSends && !self->m_delayedSends->packets.empty());

        for (PacketPtr& spPacket : self->m_processingSends)
        {
            if (bDelaySend)
            {
                // 패킷 지연 테스트용. 지연된 패킷이 send되어야 할 시간을 계산한다.
                const std::chrono::steady_clock::time_point deliverAt = delayMs > 0
                    ? std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs)
                    : std::chrono::steady_clock::time_point{};

                if (!self->m_delayedSends)
                    self->m_delayedSends = std::make_unique<DelayQueue>(*self->m_pIoContext);

                // 지연 테스트 중일때는 이미 지연 큐에서 기다리는 패킷이 있으면 그 뒤에 붙인다.
                self->queueDelayedPacket(*self->m_delayedSends, { deliverAt, std::move(spPacket) }, true);
            }
            else
            {
                // send할 패킷 큐에 패킷 입력
                self->enqueueSend(spPacket);
            }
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
        asio::post(*m_pIoContext, [self = shared_from_this()]() { self->Close(); });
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

    // 패킷 지연 테스트용 타이머를 취소하고 아직 전달하지 않은 패킷을 제거한다.
    m_delayedRecvs.reset();
    m_delayedSends.reset();

    for (size_t i = m_sendQueueIndex; i < m_sendQueue.size(); ++i)
        NetLibStats::Add(StatGauge::SendQueueBytes, -m_sendQueue[i]->GetTotalSize());

    NetLibStats::Add(StatGauge::SendQueuePackets, -static_cast<int64>(m_sendQueue.size() - m_sendQueueIndex));

    m_sendQueue.clear();
    m_sendQueueIndex = 0;

    // send 진행중인 버퍼는 취소 완료 핸들러까지 유지한다.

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
        std::lock_guard lock(self->m_sessionMutex);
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

        // 수신된 데이터 처리
        self->parseReceivedPackets();

        // recv 다시 등록
        self->postRecv();
    });
}

void Session::parseReceivedPackets()
{
    // 링버퍼에서 완전히 수신된 패킷만 꺼내서 처리한다.
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    while (IsConnected() && m_recvBuf.GetUseSize() >= static_cast<int32>(sizeof(PacketHeader)))
    {
        PacketHeader header;
        m_recvBuf.Peek(reinterpret_cast<char*>(&header), sizeof(header));

        // 패킷 헤더의 size값 검사
        if (header.size < sizeof(PacketHeader) || header.size > m_maxPacketSize - m_recvPacketReserveSize)
        {
            NetLibStats::Inc(StatCounter::InvalidPacketHeader);
            logError("Invalid packet size");
            Close();
            return;
        }

        // size 만큼 데이터가 수신되었는지 검사
        if (m_recvBuf.GetUseSize() < header.size)
            return;

        // 패킷 얻기. 패킷의 버퍼 크기는 Sidecar 공간을 추가로 확보해둔다.
        PacketPtr spPacket = m_packetPool.Alloc(static_cast<int32>(header.size) + m_recvPacketReserveSize);
        if (!spPacket)
        {
            logError("PacketPool alloc failed");
            Close();
            return;
        }

        // 패킷에 수신된 데이터 복사
        m_recvBuf.Dequeue(reinterpret_cast<char*>(spPacket->GetRawBuffer()), header.size);

        NetLibStats::Add(StatGauge::RecvBufferUsedBytes, -static_cast<int64>(header.size));
        NetLibStats::Inc(StatCounter::RecvPackets);

        const int32 delayMs = m_recvDelayMs.load();
        if (delayMs > 0 || (m_delayedRecvs && !m_delayedRecvs->packets.empty()))
        {
            // 패킷 지연 테스트용. OnRecv 호출을 늦춘다.
            if (!m_delayedRecvs)
                m_delayedRecvs = std::make_unique<DelayQueue>(*m_pIoContext);

            const std::chrono::steady_clock::time_point deliverAt = now + std::chrono::milliseconds(delayMs);
            queueDelayedPacket(*m_delayedRecvs, { deliverAt, spPacket }, false);
        }
        else
        {
            // OnRecv 호출. 패킷을 네트워크 이벤트 핸들러에 전달한다.
            deliverPacket(spPacket);
        }
    }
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
        // m_disconnectTimer가 설정되어 있을 때는 진행 중인 send가 없고, 패킷 지연 테스트용 송신 큐도 비었을 때 close한다.
        if (m_disconnectTimer && (!m_delayedSends || m_delayedSends->packets.empty()))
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

        // OnSendComplete 호출
        if (INetEventHandler* handler = self->m_spNetEventHandler->load())
            handler->OnSendComplete(self);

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

// 패킷 지연 테스트용 설정
void Session::SetSimulatedDelay(int32 recvMs, int32 sendMs)
{
    m_recvDelayMs.store(std::max(0, recvMs));
    m_sendDelayMs.store(std::max(0, sendMs));
}

// 패킷 지연 테스트용 큐에 패킷을 추가한다. m_sessionMutex를 획득한 상태에서 호출해야 한다.
void Session::queueDelayedPacket(DelayQueue& queue, DelayedPacket packet, bool bSend)
{
    const bool bEmpty = queue.packets.empty();

    // 지연 시간값을 중간에 줄여도 새 패킷의 전달 시각을 앞 패킷보다 빠르게 잡지 않는다.
    if (!bEmpty)
        packet.first = std::max(packet.first, queue.packets.back().first);

    queue.packets.push_back(std::move(packet));
    if (bEmpty)
        armDelayTimer(queue, bSend);
}

// 패킷 지연 테스트용
void Session::armDelayTimer(DelayQueue& queue, bool bSend)
{
    // 지연 시간까지 기다림
    queue.timer.expires_at(queue.packets.front().first);
    queue.timer.async_wait([self = shared_from_this(), bSend](const ErrorCode& error)
    {
        std::lock_guard lock(self->m_sessionMutex);

        std::unique_ptr<DelayQueue>& queue = bSend ? self->m_delayedSends : self->m_delayedRecvs;
        if (error || !self->IsConnected())
            return;

        // 워커가 깨어날 때 이미 전달 시각이 지난 패킷은 한 번에 순서대로 처리한다.
        // 송신 패킷은 소켓 send 대기열에 넣고, 수신 패킷은 OnRecv에 전달한다.
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        while (self->IsConnected() && 
               !queue->packets.empty() &&
               queue->packets.front().first <= now)
        {
            PacketPtr spPacket = std::move(queue->packets.front().second);

            queue->packets.pop_front();
            if (bSend)
                self->enqueueSend(spPacket);
            else
                self->deliverPacket(spPacket);
        }

        if (!self->IsConnected())
            return;

        // 아직 전달할 시간이 되지 않은 패킷은 다음번에 처리한다.
        if (!queue->packets.empty())
            self->armDelayTimer(*queue, bSend);

        // send 다시 시작
        if (bSend)
            self->startSend();
    });
}

void Session::deliverPacket(const PacketPtr& spPacket)
{
    INetEventHandler* handler = m_spNetEventHandler->load();
    if (handler)
        handler->OnRecv(shared_from_this(), spPacket);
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
