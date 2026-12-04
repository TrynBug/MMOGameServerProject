#include "pch.h"
#include "GatewayServer.h"

static GatewayServer* g_pServer = nullptr;

// 프로그램 강제종료 시 서버를 정상종료하고 종료되도록 하는 이벤트핸들러
BOOL WINAPI consoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_CLOSE_EVENT)
    {
        if (g_pServer)
            g_pServer->RequestShutdown();

        return TRUE;
    }
    return FALSE;
}

int main(int argc, char* argv[])
{
    // 콘솔 출력/입력 코드페이지를 UTF-8 로
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    // Gateway 서버 config 로드
    serverbase::ConfigParser configParser;
    if (!configParser.Load(argc, argv, "GatewayServer.ini"))
        return -1;

    // ServerBaseConfig 만들기
    serverbase::ServerBaseConfig config;
    config.serverType = ServerType::Gateway;
    config.serverId = configParser.GetInt32("Server", "Id", -1);
    config.privateIp = configParser.GetString("Server", "PrivateIP", "");
    config.publicIp  = configParser.GetString("Server", "PublicIP", "");

    config.registryIp = configParser.GetString("Registry", "IP", "127.0.0.1");
    config.registryPort = static_cast<uint16>(configParser.GetInt32("Registry", "Port", 10001));
    config.registryPollIntervalMs = configParser.GetInt32("Registry", "PollIntervalMs", 10000);
    config.useRegistry = true;

    // 게이트웨이서버는 로그인서버, 게임서버 정보를 폴링
    config.pollTargetTypes = { ServerType::Login, ServerType::Game };
    config.userCountReportMs = configParser.GetInt32("Network", "UserCountReportMs", 10000);

    config.ioContextConfig.numConcurrentThread = configParser.GetInt32("Network", "NumConcurrentThread", 0);
    config.ioContextConfig.numWorkerThread = configParser.GetInt32("Network", "NumWorkerThread", 0);
    config.ioContextConfig.initPacketSize = configParser.GetInt32("Network", "InitPacketSize", 512);
    config.ioContextConfig.maxPacketSize = configParser.GetInt32("Network", "MaxPacketSize", 65535);

    // 클라이언트용 포트 (외부 인터넷에서 접속)
    config.useClientListenServer = true;
    config.clientListenServerConfig.ip   = config.privateIp;
    config.clientListenServerConfig.port = static_cast<uint16>(configParser.GetInt32("Server", "ClientPort", -1));;
    // 클라이언트 패킷을 게임서버로 중계할 때 붙이는 [SidecarHeader][AccountId] 공간을 수신 시점에 확보한다.
    config.clientListenServerConfig.recvPacketReserveSize =
        static_cast<int32>(sizeof(netlib::SidecarHeader) + sizeof(int64));

    // 내부 서버용 포트 (게임서버/로그인서버 접속. 방화벽으로 외부 차단 권장)
    config.useInternalListenServer = true;
    config.internalListenServerConfig.ip   = config.privateIp;
    config.internalListenServerConfig.port = static_cast<uint16>(configParser.GetInt32("Server", "InternalPort", -1));

    // 컨텐츠 스레드
    config.numContentsThreads = configParser.GetInt32("Contents", "NumContentsThreads", 0);
    config.contentsUpdateMs = configParser.GetInt32("Contents", "ContentsUpdateMs", 50);

    // 로그
    config.logDir = configParser.GetString("Log", "Dir", "Logs");
    config.logLevel = Logger::StringToLogLevel(configParser.GetString("Log", "Level", "Debug"));

    serverbase::LoadMetricsConfigFromIni(config, configParser);

    // 서버 시작
    GatewayServer server;
    g_pServer = &server;

    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);

    if (!server.Initialize(config))
        return -1;

    if (!server.StartRegistryClient())
        return -1;

    if (!server.StartAccept())
        return -1;

    server.Run();
    return 0;
}
