#include "RandomTickOptimizer.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/coro/CoroTask.h"
#include "ll/api/thread/ServerThreadExecutor.h"
#include "ll/api/io/Logger.h"
#include "ll/api/io/LoggerRegistry.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Tick.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include <filesystem>
#include <functional>
#include <chrono>
#include <atomic>
#include <algorithm>

namespace random_tick_optimizer {

static Config                          config;
static std::shared_ptr<ll::io::Logger> log;
static std::atomic<bool>               pluginEnabled{false};
static std::atomic<bool>               hookInstalled{false};

// 统计
static std::atomic<uint64_t> totalTickCount{0};
static std::atomic<uint64_t> skippedByBudget{0};
static std::atomic<uint64_t> processedCount{0};

// 预算
static uint64_t         lastGameTick{0};
static std::atomic<int> budgetRemaining{0};
static int              dynBudgetPerTick{20};

using SpawnerCallback = ::std::function<void()>;

// ── 工具函数 ──────────────────────────────────────────────

Config& getConfig() { return config; }

bool loadConfig() {
    auto path = PluginImpl::getInstance().getSelf().getConfigDir() / "config.json";
    return ll::config::loadConfig(config, path);
}

bool saveConfig() {
    auto path = PluginImpl::getInstance().getSelf().getConfigDir() / "config.json";
    return ll::config::saveConfig(config, path);
}

ll::io::Logger& logger() {
    if (!log) {
        log = ll::io::LoggerRegistry::getInstance().getOrCreate("RandomTickOptimizer");
    }
    return *log;
}

// ── Hook ──────────────────────────────────────────────────
// BDS 26.60 起 LevelChunk::tickBlocks 已不存在，随机刻被并入：
//   MCAPI void LevelChunk::tickImpl(BlockSource& tickRegion, Tick const& tick, std::function<void()> spawnerCallback)
LL_TYPE_INSTANCE_HOOK(
    ChunkTickHook,
    ll::memory::HookPriority::Normal,
    LevelChunk,
    &LevelChunk::tickImpl,
    void,
    ::BlockSource& region,
    ::Tick const&  tick,
    SpawnerCallback spawnerCallback
) {
    if (!pluginEnabled.load(std::memory_order_relaxed) || !config.enabled) {
        origin(region, tick, ::std::move(spawnerCallback));
        return;
    }

    totalTickCount.fetch_add(1, std::memory_order_relaxed);

    if (config.budgetEnabled) {
        uint64_t currentTick = tick.tickID;
        if (currentTick != lastGameTick) {
            lastGameTick = currentTick;
            budgetRemaining.store(dynBudgetPerTick, std::memory_order_relaxed);
        }

        if (budgetRemaining.fetch_sub(1, std::memory_order_relaxed) <= 0) {
            skippedByBudget.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }

    processedCount.fetch_add(1, std::memory_order_relaxed);
    origin(region, tick, ::std::move(spawnerCallback));
}

// ── Level::tick Hook：测耗时动态调整预算 ─────────────────
LL_TYPE_INSTANCE_HOOK(
    LevelTickHook,
    ll::memory::HookPriority::Normal,
    Level,
    &Level::$tick,
    void
) {
    auto tickStart = std::chrono::steady_clock::now();
    origin();

    if (!pluginEnabled.load(std::memory_order_relaxed) ||
        !config.enabled ||
        !config.budgetEnabled) {
        return;
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tickStart
    ).count();

    if (elapsed > config.targetTickMs) {
        dynBudgetPerTick = std::max(1, dynBudgetPerTick - config.budgetStep);
    } else {
        dynBudgetPerTick = std::min(config.maxBudget, dynBudgetPerTick + config.budgetStep);
    }
}

// ── 统计输出协程 ──────────────────────────────────────────

void startStatsTask() {
    ll::coro::keepThis([]() -> ll::coro::CoroTask<> {
        while (pluginEnabled.load(std::memory_order_relaxed)) {
            int interval = getConfig().statsIntervalSec;
            if (interval < 1) interval = 5;
            co_await std::chrono::seconds(interval);

            if (!pluginEnabled.load(std::memory_order_relaxed)) break;

            if (getConfig().debug) {
                uint64_t total     = totalTickCount.load(std::memory_order_relaxed);
                uint64_t skipped   = skippedByBudget.load(std::memory_order_relaxed);
                uint64_t processed = processedCount.load(std::memory_order_relaxed);
                float skipPct = total > 0
                    ? static_cast<float>(skipped) / static_cast<float>(total) * 100.0f
                    : 0.0f;

                logger().info(
                    "ChunkTick(tickImpl) | dynBudget={} | total={} | processed={} | skipped={} ({:.1f}%)",
                    dynBudgetPerTick, total, processed, skipped, skipPct
                );

                totalTickCount.store(0, std::memory_order_relaxed);
                skippedByBudget.store(0, std::memory_order_relaxed);
                processedCount.store(0, std::memory_order_relaxed);
            }
        }
    }).launch(ll::thread::ServerThreadExecutor::getDefault());
}

// ── 生命周期 ──────────────────────────────────────────────

PluginImpl& PluginImpl::getInstance() {
    static PluginImpl instance;
    return instance;
}

bool PluginImpl::load() {
    std::filesystem::create_directories(getSelf().getConfigDir());
    if (!loadConfig()) {
        logger().warn("Failed to load config, saving defaults");
        saveConfig();
    }
    logger().info(
        "Loaded. budgetEnabled={}, targetTickMs={}, budgetStep={}, maxBudget={}",
        config.budgetEnabled, config.targetTickMs, config.budgetStep, config.maxBudget
    );
    return true;
}

bool PluginImpl::enable() {
    pluginEnabled.store(true, std::memory_order_relaxed);

    dynBudgetPerTick = std::min(config.maxBudget, config.budgetStep * 10);

    totalTickCount.store(0, std::memory_order_relaxed);
    skippedByBudget.store(0, std::memory_order_relaxed);
    processedCount.store(0, std::memory_order_relaxed);
    lastGameTick = 0;
    budgetRemaining.store(dynBudgetPerTick, std::memory_order_relaxed);

    if (!hookInstalled.load(std::memory_order_relaxed)) {
        int chunkRc = ChunkTickHook::hook();
        int levelRc = LevelTickHook::hook();
        hookInstalled.store(true, std::memory_order_relaxed);

        if (chunkRc == 0) {
            logger().info("Hook installed: LevelChunk::tickImpl");
        } else {
            logger().error(
                "Failed to hook LevelChunk::tickImpl (code={}), the random-tick budget will not work",
                chunkRc
            );
        }
        if (levelRc == 0) {
            logger().info("Hook installed: Level::$tick");
        } else {
            logger().warn("Failed to hook Level::$tick (code={}), budget will stay static", levelRc);
        }
    }

    startStatsTask();
    logger().info(
        "Enabled. initBudget={}, targetTickMs={}, budgetEnabled={}",
        dynBudgetPerTick, config.targetTickMs, config.budgetEnabled
    );
    return true;
}

bool PluginImpl::disable() {
    pluginEnabled.store(false, std::memory_order_relaxed);

    if (hookInstalled.load(std::memory_order_relaxed)) {
        ChunkTickHook::unhook();
        LevelTickHook::unhook();
        hookInstalled.store(false, std::memory_order_relaxed);
        logger().info("Hooks uninstalled");
    }

    logger().info("Disabled");
    return true;
}

} // namespace random_tick_optimizer

LL_REGISTER_MOD(random_tick_optimizer::PluginImpl, random_tick_optimizer::PluginImpl::getInstance());
