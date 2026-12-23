#pragma once

#include "levelup/api_client.hpp"
#include "levelup/store.hpp"
#include "levelup/ui/lobby_theme.hpp"
#include "levelup/updater.hpp"

#include <borealis.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace levelup::ui {

class LevelUpLobbyActivity : public brls::Activity {
  public:
    LevelUpLobbyActivity();
    ~LevelUpLobbyActivity() override;

    brls::View* createContentView() override;
    void onContentAvailable() override;
    void onResume() override;

  private:
    /// 掌机/底座切换（UI 缩放变化）后按新的实际像素重解码封面
    void handleDisplayScaleChanged();
    struct CoverTask {
        std::string gameId;
        std::string url;
        uint64_t generation = 0;
        brls::Image* target = nullptr;
        int texMaxW = 320;
        int texMaxH = 180;
    };

    struct ReadyCoverTask {
        uint64_t generation = 0;
        brls::Image* target = nullptr;
        int imgW = 0;
        int imgH = 0;
        std::vector<uint8_t> rgba;
    };

    void startCoverWorker();
    void stopCoverWorker();
    void coverWorkerLoop();
    void enqueueCover(const GameEntry& game, uint64_t gen, brls::Image* target, int texMaxW, int texMaxH);
    void flushReadyCovers(size_t maxPerFrame);

    void syncThemeFromSystem(bool forceRebuild);
    void applyChromeTheme();
    void applyResponsiveLayout();
    void updateHeaderUi();
    bool isForegroundActivity() const;
    /// 逻辑尺寸 / 物理像素尺寸 / UI 缩放是否与上次建网格时不一致（决定要不要重建网格）。
    bool displayMetricsChanged() const;
    void rebuildCategoryStrip();
    void rebuildGameGrid();
    /// 把当前选中的分类药丸滚进可视区（窄屏 / 分类很多时标签栏需要左右滚动）。
    void scrollCategoryStripToSelected(bool animated);
    std::vector<GameEntry> currentFilteredGames() const;
    bool isFavoriteGame(std::string_view gameId) const;
    bool toggleFavoriteGame(const GameEntry& game);

    void openSearchIme();
    void cycleCategory(int delta);
    void changePage(int delta);
    void openGameDetailModal(const GameEntry& game);
    void launchGame(const GameEntry& game);
    void openQrLoginModal();
    void openAccountModal();
    void openQuickMenuModal();
    void openPlayHistoryModal();
    void openSettingsModal();
    void openControlsGuideModal();
    void checkForUpdatesAsync(bool userInitiated);
    void openUpdateModal(const updater::UpdateManifest& manifest);
    void openGizletUpdateModal(const updater::UpdateManifest& manifest);
    void refreshOnlineDataAsync(bool notifyResult);
    void refreshUserInfoAsync();
    void applyAvatarResult(bool gotAvatar,
                           const std::string& headImgUrl,
                           std::vector<uint8_t> rgba,
                           int w,
                           int h);
    void resetAvatarState();
    void syncFavoriteRemoteAsync(const std::string& gameId, bool collect);

    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);

    Store m_store;
    AppConfig m_cfg;
    GamesLibrary m_library;
    std::vector<RecentEntry> m_recent;
    std::vector<std::string> m_favorites;
    api::UserInfo m_userInfo;
    bool m_hasUserInfo = false;
    // 服务端 userInfo.headImg 下载解码后的头像纹理（顶栏胶囊 / 账号弹窗共用）
    bool m_avatarReady = false;
    std::string m_avatarUrlLoaded;      // 已成功应用到头像的 URL
    std::vector<uint8_t> m_avatarRgba;
    int m_avatarTexW = 0;
    int m_avatarTexH = 0;
    api::PowerProductsInfo m_powerProducts;
    bool m_hasPowerProducts = false;
    std::unordered_map<std::string, api::GameDetailInfo> m_detailCache;

    std::string m_selectedCategory = "__ALL__";
    std::string m_searchQuery;
    size_t m_currentPage = 0;
    size_t m_totalPages = 1;
    static constexpr size_t kGamesPerPage = 20;
    std::atomic<uint64_t> m_gridGeneration{0};
    bool m_needsGridRebuild = false;
    bool m_isDarkTheme = false;
    int m_creditTapCount = 0;
    std::chrono::steady_clock::time_point m_lastCreditTap{};
    bool m_qMenuUnlocked = false;

    // Owned by Borealis View tree (valid while this Activity is alive)
    AmbientRootBox* m_root = nullptr;
    StyledSurfaceBox* m_creditBar = nullptr;
    brls::Label* m_creditPrefix = nullptr;
    brls::Label* m_creditName = nullptr;
    brls::Label* m_creditSuffix = nullptr;
    brls::Box* m_header = nullptr;
    brls::Image* m_brandIcon = nullptr;
    brls::Label* m_brandLabel = nullptr;
    StyledSurfaceBox* m_modeBadgeBox = nullptr;
    brls::Label* m_modeBadge = nullptr;
    StyledSurfaceBox* m_updateBadgeBox = nullptr;
    VectorIconView* m_updateBadgeIcon = nullptr;
    brls::Label* m_updateBadgeLabel = nullptr;
    StyledSurfaceBox* m_searchBox = nullptr;
    VectorIconView* m_searchIcon = nullptr;
    brls::Label* m_searchChip = nullptr;
    StyledSurfaceBox* m_accountBox = nullptr;
    VectorIconView* m_accountIcon = nullptr;
    brls::Image* m_accountAvatar = nullptr;
    brls::Label* m_accountLabel = nullptr;
    StyledSurfaceBox* m_menuBox = nullptr;
    VectorIconView* m_menuIcon = nullptr;
    brls::Label* m_menuLabel = nullptr;
    brls::Box* m_categoryBar = nullptr;
    brls::HScrollingFrame* m_categoryScroll = nullptr;
    brls::Box* m_categoryStrip = nullptr;
    /// 标签栏里的分类药丸（不含左右肩键胶囊），下标与 m_selectedCategory 对应的一支记在
    /// m_categorySelectedPill 里；窄屏上靠它把选中项滚到可视区中央，否则后面的标签看不到。
    std::vector<brls::View*> m_categoryPillViews;
    size_t m_categorySelectedPill = 0;
    bool m_categoryScrollPending = false;
    AppleScrollingFrame* m_scrollFrame = nullptr;
    brls::Box* m_footer = nullptr;
    brls::Box* m_hintRow = nullptr;
    brls::Label* m_accountHintLabel = nullptr;
    std::vector<StyledSurfaceBox*> m_footerKeycaps;
    std::vector<brls::Label*> m_footerKeycapTexts;
    std::vector<brls::Label*> m_footerActionTexts;
    brls::Label* m_countLabel = nullptr;

    // Joinable CoverLoader worker (NO detached threads)
    std::thread m_coverThread;
    std::mutex m_coverMu;
    std::condition_variable m_coverCv;
    std::deque<CoverTask> m_coverQueue;
    bool m_coverStop = false;

    std::mutex m_readyCoverMu;
    std::deque<ReadyCoverTask> m_readyCoverQueue;

    // Joinable online refresh & QR login workers
    std::thread m_netThread;
    std::atomic<bool> m_netBusy{false};

    std::thread m_userInfoThread;
    std::atomic<bool> m_userInfoBusy{false};
    std::chrono::steady_clock::time_point m_lastUserInfoRefresh{};
    std::chrono::steady_clock::time_point m_nextUserInfoRefreshAllowed{};

    std::thread m_favThread;
    std::thread m_detailThread;
    std::thread m_historyThread;

    std::thread m_qrThread;
    std::atomic<bool> m_qrCancel{false};

    // Joinable in-app updater check & download workers
    std::thread m_updateCheckThread;
    std::atomic<bool> m_updateCheckBusy{false};
    std::thread m_updateDownloadThread;
    std::atomic<bool> m_updateDownloadBusy{false};
    std::atomic<bool> m_updateCancel{false};
    std::optional<updater::UpdateManifest> m_availableUpdate;
    std::optional<updater::UpdateManifest> m_gizletAvailableUpdate;
    bool m_updatePromptShown = false;

    // 大厅预热测速：无实例、无 flow，纯探测，不消耗云游戏时长。
    // 必须用可 join 的线程并在析构时汇合，避免退出时与 curl_global_cleanup 竞争。
    std::thread m_prewarmThread;
    std::shared_ptr<std::atomic<bool>> m_prewarmCancel;
    std::atomic<bool> m_prewarmStarted{false};
    void startDialPrewarm();

    std::optional<GameEntry> m_pendingLaunchGame;

    // 上次重建封面网格时的 UI 缩放与内容区尺寸，用于分辨率/缩放变化后按新尺寸排版并重解码
    float m_coverTexScale = 0.0f;
    float m_lastLayoutW = 0.0f;
    float m_lastLayoutH = 0.0f;
    // 大厅列数现在也看物理像素宽（高 DPI 平板兜底），所以物理尺寸同样要参与变化判定
    float m_lastLayoutPhysW = 0.0f;
    float m_lastLayoutPhysH = 0.0f;

    // 窗口尺寸/UI 缩放变化与焦点恢复（用于检测浅/深系统主题切换）事件订阅
    brls::VoidEvent::Subscription m_windowSizeSub;
    bool m_windowSizeSubValid = false;
    brls::Event<bool>::Subscription m_windowFocusSub;
    bool m_windowFocusSubValid = false;
    brls::VoidEvent::Subscription m_runLoopSub;
    bool m_runLoopSubValid = false;
    std::chrono::steady_clock::time_point m_lastThemePollTime{};
    std::atomic<bool> m_lobbyCancel{false};
    uint64_t m_seenResumeEpoch = 0;
    int64_t m_lastPollWallMs = 0;
    int64_t m_lastPollSteadyMs = 0;
};

} // namespace levelup::ui
