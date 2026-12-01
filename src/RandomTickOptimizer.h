#pragma once
#include <ll/api/Config.h>
#include <ll/api/io/Logger.h>
#include <ll/api/mod/NativeMod.h>
#include <memory>
#include <atomic>

namespace random_tick_optimizer {

struct Config {
    // 配置版本。4 = 适配 BDS 26.60 / LeviLamina 26.60.x（随机刻入口改为 LevelChunk::tickImpl）
    int  version          = 4;
    bool enabled          = true;
    bool debug            = false;
    int  statsIntervalSec = 5;

    // 26.60 起 Minecraft 把「区块随机刻」并进了 LevelChunk::tickImpl，
    // 该函数同时还负责方块实体、刷怪等逻辑，跳过它会连带跳过这些内容，
    // 因此这里默认关闭「跳过」，只做统计；确认风险后再手动打开。
    bool budgetEnabled = false;
    int  targetTickMs  = 50;
    int  budgetStep    = 2;
    int  maxBudget     = 256;
};

Config&         getConfig();
bool            loadConfig();
bool            saveConfig();
ll::io::Logger& logger();

class PluginImpl {
public:
    static PluginImpl& getInstance();

    PluginImpl() : mSelf(*ll::mod::NativeMod::current()) {}

    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();

private:
    ll::mod::NativeMod& mSelf;
};

} // namespace random_tick_optimizer
