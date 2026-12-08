#include <cstdio>
#include <cstdlib>
#include <iostream>
#include "common/Clock.h"
#include "common/Password.h"
#include "service/AuthService.h"
#include "service/MessageService.h"
#include "service/ModerationService.h"
#include "service/NotificationService.h"
#include "service/ProductService.h"
#include "service/RatingService.h"
#include "service/ReturnService.h"
#include "service/SearchService.h"
#include "service/TimeoutSweeper.h"
#include "service/TradeService.h"
#include "store/Store.h"
#include "ui/WebUI.h"


int main(int argc, char** argv){
    printf("genshin impact activate!\n");

    if (!passwordSelfTest()) {
        std::cerr << "[boot] password self-test failed, refusing to start\n";
        return 1;
    }

    Store store;
    SystemClock clock;   // Clock 是接口，实际用系统时钟；测试时可换成 FakeClock

    AuthService auth(store, clock);
    ProductService product(store, clock);
    TradeService trade(store, clock);
    ReturnService returns(store, clock);
    SearchService search(store, clock);
    RatingService ratings(store, clock);
    ModerationService moderation(store, clock);
    NotificationService notifications(store, clock);
    // 注意声明顺序：messages 必须写在 sweeper 之前（sweeper 析构时先停线程，但仍持有引用）。
    MessageService messages(store, clock);

    // 管理员账号由系统预置，不开放自助注册（REQ-003 / D-001）。
    const char* adminUser = std::getenv("OI_ADMIN_USER");
    const char* adminPass = std::getenv("OI_ADMIN_PASSWORD");
    const std::string presetUser = adminUser && *adminUser ? adminUser : "admin";
    const std::string presetPass = adminPass && *adminPass ? adminPass : "admin1234";
    Result<long long> preset = auth.ensurePresetAdmin(presetUser, presetPass);
    if (!preset.ok()) {
        std::cerr << "[boot] preset admin failed: " << preset.msg << "\n";
        return 1;
    }
    std::cout << "[boot] preset admin: " << presetUser << " / " << presetPass
              << " (id=" << preset.value << ")\n";

    // 后台每 30 秒扫描一次超时（REQ-007 / REQ-012 / REQ-014 / REQ-015 / REQ-016 / REQ-006）。
    // 必须声明在上面几个 Service 之后：析构顺序与声明相反，sweeper 会先停掉线程。
    TimeoutSweeper sweeper(product, trade, returns, messages);

    // 端口可选：app.exe 8080；线程数可选：app.exe 8080 24（0/省略 = 按公式自动估算）
    unsigned short port = 8080;
    if (argc > 1) {
        int parsed = std::atoi(argv[1]);
        if (parsed > 0 && parsed <= 65535) port = static_cast<unsigned short>(parsed);
        else std::cerr << "invalid port: " << argv[1] << ", fallback to 8080\n";
    }
    unsigned threads = 0;
    if (argc > 2) {
        int parsed = std::atoi(argv[2]);
        if (parsed > 0 && parsed <= 256) threads = static_cast<unsigned>(parsed);
        else std::cerr << "invalid thread count: " << argv[2] << ", fallback to auto\n";
    }

    WebUI ui(auth, product, trade, returns, search, ratings, moderation,
             notifications, messages, port, threads);
    ui.run();
    return 0;
}
