#include "pch.h"
#include "GameServer.h"

// 프로그램 강제종료 시 서버를 정상종료하고 종료되도록 하는 이벤트핸들러
BOOL WINAPI consoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_CLOSE_EVENT)
    {
        // 핸들러는 별도 스레드에서 호출된다. 생성 전/소멸 후 구간을 대비해 null 허용 접근자를 쓴다.
        if (GameServer* pServer = GameServer::InstanceOrNull())
            pServer->RequestShutdown();
        return TRUE;
    }
    return FALSE;
}

int main(int argc, char* argv[])
{
    // 콘솔 출력/입력 코드페이지를 UTF-8 로
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    // GameServer config 로드
    serverbase::ConfigParser configParser;
    if (!configParser.Load(argc, argv, "GameServer.ini"))
        return -1;

    // ServerBaseConfig 만들기
    serverbase::ServerBaseConfig config;
    config.serverType = ServerType::Game;
    config.serverId   = configParser.GetInt32("Server", "Id", 200);
    config.privateIp = configParser.GetString("Server", "PrivateIP", "");
    config.publicIp  = configParser.GetString("Server", "PublicIP", "");

    config.registryIp   = configParser.GetString("Registry", "IP", "127.0.0.1");
    config.registryPort = static_cast<uint16>(configParser.GetInt32("Registry", "Port", 10001));
    config.useRegistry  = true;

    // 게임서버는 게이트웨이와 커뮤니케이션서버 정보를 폴링한다.
    config.pollTargetTypes   = { ServerType::Gateway, ServerType::Communication };
    config.userCountReportMs = configParser.GetInt32("Network", "UserCountReportMs", 10000);

    config.ioContextConfig.numConcurrentThread = configParser.GetInt32("Network", "NumConcurrentThread", 0);
    config.ioContextConfig.numWorkerThread     = configParser.GetInt32("Network", "NumWorkerThread", 0);
    config.ioContextConfig.initPacketSize      = configParser.GetInt32("Network", "InitPacketSize", 512);
    config.ioContextConfig.maxPacketSize       = configParser.GetInt32("Network", "MaxPacketSize", 65535);

    // 게임서버는 클라이언트와 직접 통신하지 않음
    config.useClientListenServer = false;

    // 내부 서버용 포트 (커뮤니케이션서버 등이 게임서버로 connect)
    config.useInternalListenServer = true;
    config.internalListenServerConfig.ip   = config.privateIp;
    config.internalListenServerConfig.port = static_cast<uint16>(configParser.GetInt32("Server", "InternalPort", -1));

    // 컨텐츠 스레드
    // ini의 NumContentsThreads가 0이면 CPU 코어 수 - 1로 자동 설정
    config.numContentsThreads = configParser.GetInt32("Contents", "NumContentsThreads", 0);
    if (config.numContentsThreads <= 0)
    {
        const int32 coreCount = static_cast<int32>(std::thread::hardware_concurrency());
        config.numContentsThreads = (coreCount > 1) ? (coreCount - 1) : 1;
    }
    config.contentsUpdateMs   = configParser.GetInt32("Contents", "ContentsUpdateMs", 50);

    // 로그
    config.logDir   = configParser.GetString("Log", "Dir", "Logs");
    config.logLevel = Logger::StringToLogLevel(configParser.GetString("Log", "Level", "Debug"));

    serverbase::LoadMetricsConfigFromIni(config, configParser);

    // DB 설정 ([AccountDB] + [GameDB]). ServerBase가 Initialize 때 알아서 연결한다.
    serverbase::LoadDBConfigFromIni(config, configParser);

    // 서버 시작
    GameServer server;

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
