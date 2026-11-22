#include "NetServer.h"
#include "IoContext.h"
#include "Session.h"

#include <unordered_map>

namespace netlib
{

struct NetServer::State : std::enable_shared_from_this<State>
{
    explicit State(IoContext* pIoContext) : pIoContext(pIoContext) {}

    // accept 완료통지 받기를 등록한다.
    void postAccept()
    {
        // 비동기로 accept 완료통지를 기다린다.
        acceptor->async_accept([self = shared_from_this(), generation = acceptGeneration](const ErrorCode& error, Tcp::socket socket)
        {
            std::lock_guard lock(self->acceptMutex);

            if (!self->acceptor || generation != self->acceptGeneration || !self->pIoContext->IsRunning())
                return;

            // 세션 등록
            if (!error)
            {
                self->registerSession(std::move(socket));
            }
            else if (INetEventHandler* handler = self->spNetEventHandler->load())
            {
                handler->OnLog(LogLevel::Error, nullptr, "Accept failed: " + error.message());
            }

            // 사용자 콜백에서 리스너를 중지하거나 재시작할 수 있으므로 한번더 체크
            if (self->acceptor && generation == self->acceptGeneration && self->pIoContext->IsRunning())
                self->postAccept();
        });
    }

    // 세션 등록
    void registerSession(Tcp::socket socket)
    {
        ErrorCode error;
        const Tcp::endpoint remote = socket.remote_endpoint(error);
        if (error)
            return;

        Session::SetSocketOptions(socket, config.bUseNagle);

        const int64 sessionId = nextSessionId++;

        SessionPtr spSession = std::make_shared<Session>(
            pIoContext->getContext(), 
            pIoContext->GetPacketPool(), 
            pIoContext->GetConfig().maxPacketSize,
            sessionId, 
            std::move(socket), 
            remote, 
            config.recvBufSize, 
            config.recvPacketReserveSize,
            spNetEventHandler, 
            [weak = weak_from_this()](int64 id)
            {
                if (std::shared_ptr<State> self = weak.lock())
                {
                    std::lock_guard lock(self->sessionMutex);
                    self->sessions.erase(id);
                }
            });

        // OnAccept와 OnConnect 실행 중에도 세션 ID로 조회할 수 있도록 먼저 등록한다.
        {
            std::lock_guard lock(sessionMutex);
            sessions.emplace(sessionId, spSession);
        }

        // 세션 recv 시작
        spSession->Start(true);
    }

    void shutdown()
    {
        {
            std::lock_guard lock(acceptMutex);
            bShutdown = true;
            acceptor.reset();
        }

        std::vector<SessionPtr> activeSessions;
        {
            std::lock_guard lock(sessionMutex);

            activeSessions.reserve(sessions.size());
            for (const auto& [id, spSession] : sessions)
                activeSessions.push_back(spSession);
        }

        // 세션의 Close()가 세션 맵에서 자신을 제거하기 때문에 락 밖에서 호출한다.
        for (const SessionPtr& spSession : activeSessions)
            spSession->Close();

        // 모든 소켓을 먼저 닫은 뒤 OnRecv 콜백 완료를 기다린다. 대기 중에는 State 락을 잡지 않는다.
        for (const SessionPtr& spSession : activeSessions)
            spSession->WaitForRecvCallback();

        // 네트워크 이벤트 핸들러 제거
        spNetEventHandler->store(nullptr);
    }

    IoContext* pIoContext;         // I/O 컨텍스트
    NetServerConfig config;        // config. listen 주소, backlog, 새 세션의 버퍼 설정

    std::shared_ptr<std::atomic<INetEventHandler*>> spNetEventHandler = std::make_shared<std::atomic<INetEventHandler*>>(nullptr); // 세션의 네트워크 이벤트 핸들러. 각 서버에서 NetServer 초기화할때 전달해줌
    
    bool bShutdown = false;                 // Shutdown 이후 새 리스닝을 차단한다.

    std::shared_ptr<std::function<void()>> spShutdown; // shutdown 될때 수행할 작업

    std::recursive_mutex acceptMutex;       // 리스너 보호 mutex
    std::unique_ptr<Tcp::acceptor> acceptor; // 현재 리스너. empty면 accept 중지 상태임
    uint64 acceptGeneration = 0;           // listen이 여러번 수행됐을 경우 현재 accept 완료통지가 가장최근의 리스너에서 온건지 판단할때 사용함
    int64 nextSessionId = 1;               // 다음 세션ID

    std::mutex sessionMutex;               // 세션 맵 보호 mutex
    std::unordered_map<int64, SessionPtr> sessions; // 세션 맵. Key=세션ID
};

NetServer::NetServer(IoContext* pIoContext)
    : m_state(std::make_shared<State>(pIoContext))
{
}

NetServer::~NetServer()
{
    Shutdown();
}

bool NetServer::Initialize(const NetServerConfig& config)
{
    State& state = *m_state;

    if (!state.pIoContext ||
        !state.pIoContext->IsRunning() ||
        state.bShutdown ||
        state.acceptor ||
        config.recvBufSize <= static_cast<int32>(sizeof(PacketHeader)))
    {
        return false;
    }

    if (config.recvPacketReserveSize < 0)
        return false;

    const int32 maxReserveSize = GetMaxPacketSize() - static_cast<int32>(sizeof(PacketHeader));
    if (config.recvPacketReserveSize > maxReserveSize)
        return false;

    // 종료될때 수행할 작업 등록
    if (!state.spShutdown)
    {
        state.spShutdown = std::make_shared<std::function<void()>>([weak = state.weak_from_this()]()
        {
            if (std::shared_ptr<State> self = weak.lock())
                self->shutdown();
        });

        if (!state.pIoContext->registerShutdownCallback(state.spShutdown))
            return false;
    }

    state.config = config;
    return true;
}

bool NetServer::StartAccept()
{
    State& state = *m_state;

    std::lock_guard lock(state.acceptMutex);

    if (state.bShutdown || state.acceptor || !state.spShutdown || !state.pIoContext->IsRunning())
        return false;

    // accept 바인딩 ip
    ErrorCode error;
    const asio::ip::address_v4 address = state.config.ip.empty()
        ? asio::ip::address_v4::any()
        : asio::ip::make_address_v4(state.config.ip, error);
    if (error)
        return false;

    // accept 시작. accept 했을 때 IoContext와 연결된 소켓이 반환되도록 설정한다.
    std::unique_ptr<Tcp::acceptor> acceptor = std::make_unique<Tcp::acceptor>(state.pIoContext->getContext());
    acceptor->open(Tcp::v4(), error);

    if (!error)
        acceptor->bind(Tcp::endpoint(address, state.config.port), error);

    if (!error)
        acceptor->listen(state.config.backlog, error);

    if (error)
        return false;

    state.acceptor = std::move(acceptor);
    ++state.acceptGeneration;

    // accept 완료통지 받기 시작
    state.postAccept();

    return true;
}

void NetServer::StopAccept()
{
    std::lock_guard lock(m_state->acceptMutex);
    m_state->acceptor.reset();
}

void NetServer::Shutdown()
{
    std::shared_ptr<State> spState = m_state;
    spState->shutdown();
}

void NetServer::SetEventHandler(INetEventHandler* handler)
{
    std::lock_guard lock(m_state->acceptMutex);
    if (!m_state->bShutdown)
        m_state->spNetEventHandler->store(handler);
}

std::shared_ptr<ISession> NetServer::FindSession(int64 sessionId)
{
    std::lock_guard lock(m_state->sessionMutex);
    const auto iter = m_state->sessions.find(sessionId);
    if (iter == m_state->sessions.end())
        return nullptr;
    
    return iter->second;
}

void NetServer::RemoveSession(int64 sessionId)
{
    SessionPtr spSession;
    {
        std::lock_guard lock(m_state->sessionMutex);
        const auto iter = m_state->sessions.find(sessionId);
        if (iter != m_state->sessions.end())
            spSession = iter->second;
    }

    if (spSession)
        spSession->Close();
}

int32 NetServer::GetSessionCount()
{
    std::lock_guard lock(m_state->sessionMutex);
    return static_cast<int32>(m_state->sessions.size());
}

INetEventHandler* NetServer::GetEventHandler()
{
    return m_state->spNetEventHandler->load();
}

PacketPool& NetServer::GetPacketPool()
{
    return m_state->pIoContext->GetPacketPool();
}

int32 NetServer::GetMaxPacketSize() const
{
    return m_state->pIoContext->GetConfig().maxPacketSize;
}

void NetServer::OnSessionDisconnected(std::shared_ptr<ISession> spSession)
{
    if (spSession)
        RemoveSession(spSession->GetId());
}

void NetServer::ScheduleAt(std::chrono::steady_clock::time_point deliverAt, std::function<void()> fn)
{
    m_state->pIoContext->ScheduleAt(deliverAt, std::move(fn));
}

} // namespace netlib
