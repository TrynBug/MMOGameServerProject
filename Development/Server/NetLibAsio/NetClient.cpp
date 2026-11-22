#include "NetClient.h"
#include "IoContext.h"
#include "Session.h"
#include "../NetLibCommon/NetLibStats.h"

#include <algorithm>
#include <unordered_map>

namespace netlib
{

struct NetClient::State : std::enable_shared_from_this<State>
{
    explicit State(IoContext* pIoContext) : pIoContext(pIoContext) {}

    // 연결 시도
    // 이 함수는 State의 mutex를 획득하고 호출해야한다.
    bool postConnect()
    {
        if (bShutdown || !pIoContext->IsRunning())
            return false;

        // IoContext와 연결된 소켓을 만든다. 
        connectingSocket = std::make_unique<Tcp::socket>(pIoContext->getContext());

        NetLibStats::Inc(StatCounter::ConnectPosted);

        // 비동기로 connect 작업 등록
        connectingSocket->async_connect(remote, [self = shared_from_this(), generation = generation](const ErrorCode& error)
        {
            std::lock_guard lock(self->mutex);
            if (generation != self->generation || !self->pIoContext->IsRunning())
                return;

            NetLibStats::Inc(StatCounter::ConnectCompleted);

            std::unique_ptr<Tcp::socket> socket = std::move(self->connectingSocket);
            if (error)
            {
                NetLibStats::Inc(StatCounter::ConnectFailed);

                if (INetEventHandler* handler = self->spNetEventHandler->load())
                    handler->OnLog(LogLevel::Info, nullptr, "Connect failed: " + error.message());

                // 오류 발생 시 재연결 작업을 등록한다.
                if (generation == self->generation)
                    self->scheduleReconnect();

                return;
            }

            // conenct 성공. 세션 시작
            self->startSession(std::move(*socket));
        });

        return true;
    }

    void startSession(Tcp::socket socket)
    {
        Session::SetSocketOptions(socket, config.bUseNagle);

        SessionPtr spSession = std::make_shared<Session>(
            pIoContext->getContext(), 
            pIoContext->GetPacketPool(), 
            pIoContext->GetConfig().maxPacketSize,
            nextSessionId++, 
            std::move(socket), 
            remote, 
            config.recvBufSize, 
            0,
            spNetEventHandler, 
            [weak = weak_from_this(), generation = generation](int64 id)
            {
                if (std::shared_ptr<State> self = weak.lock())
                {
                    std::lock_guard lock(self->mutex);

                    // Session::Close()가 OnDisconnect 콜백을 호출한 뒤에 이 세션을 제거한다.
                    self->sessions.erase(id);

                    // 재연결 작업 등록
                    if (generation == self->generation && self->session && self->session->GetId() == id)
                    {
                        self->session.reset();
                        self->scheduleReconnect();
                    }
                }
            });

        // 세션 map에 등록
        sessions.emplace(spSession->GetId(), spSession);
        session = spSession;
        spSession->Start(false);
    }

    // 재연결 작업 등록
    // 이 함수는 State의 mutex를 획득하고 호출해야한다.
    void scheduleReconnect()
    {
        if (bShutdown || !config.bAutoReconnect || !pIoContext->IsRunning())
            return;

        // 재연결 타이머에 재연결 작업을 비동기로 등록한다. 설정한 시간 후에 재연결 작업이 시행된다.
        reconnectTimer = std::make_unique<asio::steady_timer>(pIoContext->getContext());
        reconnectTimer->expires_after(std::chrono::milliseconds(std::max(1, config.reconnectIntervalMs)));
        reconnectTimer->async_wait([self = shared_from_this(), generation = generation](const ErrorCode& error)
        {
            std::lock_guard lock(self->mutex);
            if (!error && generation == self->generation)
            {
                self->reconnectTimer.reset();
                self->postConnect();
            }
        });
    }

    void shutdown()
    {
        std::vector<SessionPtr> activeSessions;
        {
            std::lock_guard lock(mutex);

            bShutdown = true;

            cancelConnect();
            session.reset();

            activeSessions.reserve(sessions.size());
            for (const auto& [id, spSession] : sessions)
                activeSessions.push_back(spSession);
        }

        // Close()가 세션 락을 잡고 정리 콜백에서 State 락을 다시 잡으므로 여기서는 State 락을 푼다.
        for (const SessionPtr& spSession : activeSessions)
            spSession->Close();

        // 일반 Disconnect와 달리 최종 Shutdown은 네트워크 이벤트 핸들러를 제거하기 전에 OnRecv 콜백 완료까지 기다린다.
        for (const SessionPtr& spSession : activeSessions)
            spSession->WaitForRecvCallback();

        // 네트워크 이벤트 핸들러 제거
        spNetEventHandler->store(nullptr);
    }

    // 연결시도 취소
    void cancelConnect()
    {
        ++generation;
        reconnectTimer.reset();
        connectingSocket.reset();
    }

public:
    IoContext* pIoContext;      // 라이브러리에서 공유하는 IoContext
    NetClientConfig config;     // config. 수신 버퍼 크기, 소켓 옵션, 자동 재연결 설정
    Tcp::endpoint remote;       // 접속 주소

    std::shared_ptr<std::atomic<INetEventHandler*>> spNetEventHandler = std::make_shared<std::atomic<INetEventHandler*>>(nullptr); // 네트워크 이벤트 핸들러

    std::recursive_mutex mutex; // state lock

    bool bShutdown = false;
    std::shared_ptr<std::function<void()>> spShutdown; // IoContext가 shutdown 될때 수행할 작업

    SessionPtr session;        // 연결에 성공한 현재 세션
    std::unordered_map<int64, SessionPtr> sessions; // 세션 map. 현재 세션과 아직 완전히 제거되지 않은 이전 세션이 있음

    std::unique_ptr<Tcp::socket> connectingSocket; // 연결 시도 중인 소켓

    std::unique_ptr<asio::steady_timer> reconnectTimer; // 재연결 작업을 등록하는 타이머
    uint64 generation = 0;    // 이전 connect 완료통지와 현재 connect 완료통지 구분용 값
    int64 nextSessionId = 1;   // 다음 세션ID
};

NetClient::NetClient(IoContext* pIoContext)
    : m_state(std::make_shared<State>(pIoContext))
{
}

NetClient::~NetClient()
{
    Shutdown();
}

bool NetClient::Initialize(const NetClientConfig& config)
{
    State& state = *m_state;

    std::lock_guard lock(state.mutex);

    if (!state.pIoContext ||
        !state.pIoContext->IsRunning() ||
        state.bShutdown ||
        config.recvBufSize <= static_cast<int32>(sizeof(PacketHeader)))
    {
        return false;
    }

    // IoContext가 Shutdown 될때 수행할 작업 등록
    if (!state.spShutdown)
    {
        std::shared_ptr<std::function<void()>> spShutdown = std::make_shared<std::function<void()>>([weak = state.weak_from_this()]()
        {
            if (std::shared_ptr<State> self = weak.lock())
                self->shutdown();
        });

        if (!state.pIoContext->registerShutdownCallback(spShutdown))
            return false;

        state.spShutdown = std::move(spShutdown);
    }

    state.config = config;
    return true;
}

void NetClient::Shutdown()
{
    std::shared_ptr<State> spState = m_state;
    spState->shutdown();
}

void NetClient::SetEventHandler(INetEventHandler* handler)
{
    std::lock_guard lock(m_state->mutex);
    if (!m_state->bShutdown)
        m_state->spNetEventHandler->store(handler);
}

// 연결 시도. 연결 성공 완료통지는 OnConnect로 온다.
bool NetClient::Connect(const std::string& ip, uint16 port)
{
    std::shared_ptr<State> spState = m_state;

    ErrorCode error;
    const asio::ip::address_v4 address = asio::ip::make_address_v4(ip, error);
    if (error)
        return false;

    SessionPtr spOldSession;
    uint64 generation;
    {
        std::lock_guard lock(spState->mutex);

        if (spState->bShutdown || !spState->spShutdown || !spState->pIoContext->IsRunning())
            return false;

        spState->cancelConnect();

        generation = spState->generation;
        spOldSession = std::move(spState->session);
        spState->remote = Tcp::endpoint(address, port);
    }

    // 기존 세션 닫기. Close()가 OnDisconnect와 세션 정리 콜백을 호출하기 때문에 state lock 밖에서 실행한다.
    if (spOldSession)
        spOldSession->Close();

    std::lock_guard lock(spState->mutex);

    // 기존 세션을 닫는 사이 Shutdown()이나 다른 Connect()가 세대를 변경했을 수 있다.
    if (generation != spState->generation)
        return false;

    // 연결 시도
    return spState->postConnect();
}

void NetClient::Disconnect()
{
    std::shared_ptr<State> spState = m_state;
    SessionPtr spSession;
    {
        std::lock_guard lock(spState->mutex);
        // 세대를 먼저 변경해 현재 세션을 닫을 때 자동 재접속 예약을 막는다.
        spState->cancelConnect();
        spSession = std::move(spState->session);
    }
    if (spSession)
        spSession->Close();
}

std::shared_ptr<ISession> NetClient::GetSession()
{
    std::lock_guard lock(m_state->mutex);
    return m_state->session;
}

bool NetClient::IsConnected()
{
    std::shared_ptr<ISession> spSession = GetSession();
    return spSession && spSession->IsConnected();
}

INetEventHandler* NetClient::GetEventHandler()
{
    return m_state->spNetEventHandler->load();
}

PacketPool& NetClient::GetPacketPool()
{
    return m_state->pIoContext->GetPacketPool();
}

int32 NetClient::GetMaxPacketSize() const
{
    return m_state->pIoContext->GetConfig().maxPacketSize;
}

void NetClient::OnSessionDisconnected(std::shared_ptr<ISession> spSession)
{
    if (spSession)
        spSession->Disconnect();
}

void NetClient::ScheduleAt(std::chrono::steady_clock::time_point deliverAt, std::function<void()> fn)
{
    m_state->pIoContext->ScheduleAt(deliverAt, std::move(fn));
}

} // namespace netlib
