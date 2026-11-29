#include "AppService.h"

#include "Dispatcher.h"
#include "EdmConfig.h"
#include "ITaskObserver.h"
#include "database/DownloadDatabase.h"
#include "database/TaskModel.h"
#include "database/TaskModelConversion.h"
#include "downloader/DownloadTask.h"
#include "downloader/DownloadTypes.h"
#include "scripting/engine/ScriptEventBus.h"
#include "scripting/engine/ScriptingBootstrap.h"
#include "utils/TaskLogger.h"
#include "utils/TimeUtils.h"
#include "utils/Utils.h"

#include <QFile>
#include <QMetaObject>
#include <QTimer>

#include <glaze/glaze.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

namespace edm {

using script::AfterFetchMetaEvent;
using script::BeforeCreateTaskEvent;
using script::BeforeFetchMetaEvent;
using script::HookId;
using script::TaskNotifyEvent;

namespace {

/// 终态判定（与 Dispatcher 的回收规则保持一致）
bool isTerminalState(TaskState state) {
    return state == TaskState::Finished || state == TaskState::Failed || state == TaskState::Canceled;
}

Expected<> validateTaskSettings(TaskSettings const& settings) {
    if (settings.url.empty()) return makeStringError("URL 不能为空");
    if (settings.fileName.empty()) return makeStringError("文件名不能为空");
    if (settings.saveDir.empty()) return makeStringError("保存目录不能为空");
    if (settings.bandLimit < 0) return makeStringError("带宽限制不能为负数");
    switch (settings.threadCount) {
    case 4:
    case 8:
    case 16:
    case 32:
        break;
    default:
        return makeStringError("线程数必须是 4、8、16 或 32");
    }
    if (!settings.customHeaders.empty()) {
        std::map<std::string, std::string> headers;
        if (glz::read_json(headers, settings.customHeaders)) {
            return makeStringError("自定义请求头必须是 JSON 对象");
        }
    }
    return {};
}

void applyTaskSettings(TaskModel& model, TaskHeaderModel& header, TaskSettings const& settings) {
    model.url           = settings.url;
    model.fileName      = settings.fileName;
    model.saveDir       = settings.saveDir;
    model.userAgent     = settings.userAgent;
    model.pageUrl       = settings.pageUrl;
    model.pageTitle     = settings.pageTitle;
    model.customHeaders = settings.customHeaders;
    model.bandLimit     = settings.bandLimit;
    model.threadCount   = settings.threadCount;
    model.useProxy      = settings.useProxy;
    model.category      = utils::resolveFileCategory(model.fileName);
    header.origin       = settings.origin;
    header.referer      = settings.referer;
    header.cookie       = settings.cookie;
}

} // namespace

struct AppService::Impl : public ITaskObserver {
    AppService* owner{nullptr};

    std::unique_ptr<DownloadDatabase> database_;
    std::unique_ptr<Dispatcher>       dispatcher_;

    // ---- 脚本扩展系统（由 EdmApplication 接线，可为 null）----
    script::ScriptingBootstrap* scripting_{nullptr};

    // ---- 脚本通知辅助状态（引擎线程写入，主线程消费）----
    std::mutex                 scriptNotifyMutex_;
    std::set<int>              activeTasks_;   // 正在 Running 的任务（progress 汇总用）
    std::map<int, bool>        resumingFlags_; // Paused 到 Running 恢复链的标记
    std::map<int, std::string> lastErrors_;    // onError 记录，taskFailed 事件取用

    // ---- 后台执行器（两条车道）----
    // 引擎的 createTask/pause/resume/cancel/removeTask 都会阻塞（元信息探测、
    // join worker、整文件 MD5 校验），全部丢到后台线程执行，GUI 只读原子状态。
    //
    // 分两条车道的原因：派发/继续/重新下载会因为在做网络探测而长时间占住线程，
    // 若暂停/取消排在它后面，用户看到的就还是"任务不响应任何操作"。
    //   dispatchQueue_：派发类（可长时间阻塞）
    //   controlQueue_ ：打断类（暂停/取消/删除），必须随叫随到
    std::thread                       dispatchThread_;
    std::thread                       controlThread_;
    std::mutex                        queueMutex_;
    std::condition_variable           queueCv_;
    std::deque<std::function<void()>> dispatchQueue_;
    std::deque<std::function<void()>> controlQueue_;
    std::atomic<bool>                 stopping_{false};

    explicit Impl(AppService* owner) : owner(owner) {
        // 构造即建库、建调度器并接线本观察器（路径来自 EdmConfig）。
        database_       = std::make_unique<DownloadDatabase>();
        dispatcher_     = std::make_unique<Dispatcher>(this);
        dispatchThread_ = std::thread([this] { executorLoop(dispatchQueue_); });
        controlThread_  = std::thread([this] { executorLoop(controlQueue_); });
    }

    ~Impl() override { stopExecutor(); }

    // ---------- 后台执行器 ----------

    /// 派发类任务（可能长时间阻塞）
    void postDispatch(std::function<void()> job) { post(dispatchQueue_, std::move(job)); }

    /// 打断类任务（暂停/取消/删除）：独立车道，不会被派发任务堵住
    void postControl(std::function<void()> job) { post(controlQueue_, std::move(job)); }

    void post(std::deque<std::function<void()>>& queue, std::function<void()> job) {
        if (stopping_.load(std::memory_order_acquire)) return;
        {
            std::lock_guard lock(queueMutex_);
            if (stopping_.load(std::memory_order_relaxed)) return;
            queue.push_back(std::move(job));
        }
        queueCv_.notify_all();
    }

    void executorLoop(std::deque<std::function<void()>>& queue) {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lock(queueMutex_);
                queueCv_.wait(lock, [this, &queue] { return stopping_.load() || !queue.empty(); });
                if (queue.empty()) return; // 只有停止且本车道已排空才会走到这里
                job = std::move(queue.front());
                queue.pop_front();
            }
            try {
                job();
            } catch (std::exception const& e) {
                qWarning() << "AppService: background job failed:" << e.what();
            }
        }
    }

    /// 停止并排空两条车道。必须在 reset dispatcher/database 之前调用。
    void stopExecutor() {
        stopping_.store(true, std::memory_order_release);
        queueCv_.notify_all();
        if (dispatchThread_.joinable()) dispatchThread_.join();
        if (controlThread_.joinable()) controlThread_.join();
    }

    /// 回到 GUI 线程执行（对象已销毁时 Qt 自动丢弃该事件）
    void runOnGui(std::function<void()> fn) { QMetaObject::invokeMethod(owner, std::move(fn), Qt::QueuedConnection); }

    /// 后台线程上报操作失败
    void reportError(int taskId, QString const& prefix, QString const& message) {
        runOnGui([this, taskId, prefix, message] {
            if (stopping_.load(std::memory_order_acquire)) return;
            emit owner->taskError(taskId, prefix + message);
        });
    }

    // ---------- 脚本钩子 ----------

    /// beforeCreateTask：主线程同步派发（createTask 本就在 GUI 线程）。
    /// 事件字段写入 model（taskId 尚未分配，此时为 0）。
    /// @return cancelled=true 时 reason 为取消原因。
    bool fireBeforeCreateTask(TaskModel& model) {
        auto* bus = scripting_ ? scripting_->eventBus() : nullptr;
        if (!bus || !bus->hasListeners(HookId::BeforeCreateTask)) return false;

        auto ev         = std::make_shared<BeforeCreateTaskEvent>();
        ev->url         = model.url;
        ev->fileName    = model.fileName;
        ev->saveDir     = model.saveDir;
        ev->bandLimit   = model.bandLimit;
        ev->threadCount = model.threadCount;
        ev->userAgent   = model.userAgent;
        ev->useProxy    = model.useProxy;

        bool const cancelled = bus->fireBeforeCreateTask(ev);
        if (cancelled) return true;

        // 写回 model（含脚本注入的自定义请求头 / origin 等浏览器语义头）
        model.url         = ev->url;
        model.fileName    = ev->fileName;
        model.saveDir     = ev->saveDir;
        model.bandLimit   = ev->bandLimit;
        model.threadCount = ev->threadCount;
        model.userAgent   = ev->userAgent;
        model.useProxy    = ev->useProxy;

        std::map<std::string, std::string> custom;
        for (auto const& line : ev->headers) {
            auto const sep = line.find(':');
            if (sep == std::string::npos) continue;
            auto key = line.substr(0, sep);
            auto val = line.substr(sep + 1);
            if (!val.empty() && val.front() == ' ') val.erase(0, 1);
            custom[std::move(key)] = std::move(val);
        }
        if (!custom.empty()) {
            auto buffer         = glz::write_json(custom);
            model.customHeaders = buffer ? std::move(*buffer) : std::string{};
        }
        return false;
    }

    /// 可变元信息钩子（beforeFetchMeta / afterFetchMeta）：在主线程执行。
    /// 事件由 ctx 构造，脚本改写直接落在 ctx 上（调用线程正阻塞等待，无并发），
    /// 随后立即持久化到数据库。@return 取消结果。
    HookResult fireMutableMetaHookMain(HookId hook, std::shared_ptr<TaskContext> const& ctx) {
        auto* bus = scripting_ ? scripting_->eventBus() : nullptr;
        if (!bus || !ctx) return {};

        if (hook == HookId::BeforeFetchMeta) {
            auto ev       = std::make_shared<BeforeFetchMetaEvent>();
            ev->taskId    = ctx->id;
            ev->url       = ctx->url;
            ev->userAgent = ctx->userAgent;
            ev->origin    = ctx->origin;
            ev->referer   = ctx->referer;
            ev->cookie    = ctx->cookie;
            ev->headers   = ctx->headers;
            ev->useProxy  = ctx->proxyUrl.has_value();
            ev->proxyUrl  = ctx->proxyUrl.value_or("");

            bool const cancelled = bus->fireBeforeFetchMeta(ev);
            ctx->url             = ev->url;
            ctx->userAgent       = ev->userAgent;
            ctx->origin          = ev->origin;
            ctx->referer         = ev->referer;
            ctx->cookie          = ev->cookie;
            ctx->headers         = ev->headers;
            ctx->proxyUrl        = ev->proxyUrl.empty() ? std::nullopt : std::optional<std::string>(ev->proxyUrl);
            persistContext(*ctx);
            persistHeaders(*ctx);
            if (cancelled) return HookResult{true, ev->cancelReason()};
            return {};
        }

        // afterFetchMeta：元信息已就绪，文件名已解析（尚未预分配磁盘）
        auto ev       = std::make_shared<AfterFetchMetaEvent>();
        ev->taskId    = ctx->id;
        ev->url       = ctx->url;
        ev->userAgent = ctx->userAgent;
        ev->origin    = ctx->origin;
        ev->referer   = ctx->referer;
        ev->cookie    = ctx->cookie;
        ev->headers   = ctx->headers;
        ev->fileName  = ctx->fileName;
        if (ctx->metaInfo) {
            auto const& meta       = *ctx->metaInfo;
            ev->finalUrl           = meta.finalUrl;
            ev->supportRange       = meta.supportRange;
            ev->fileSize           = meta.fileSize.value_or(kInvalidFileSize);
            ev->contentType        = meta.contentType;
            ev->etag               = meta.etag;
            ev->lastModified       = meta.lastModified;
            ev->contentDisposition = meta.contentDisposition;
            ev->md5                = meta.md5;
        }

        bool const cancelled = bus->fireAfterFetchMeta(ev);
        ctx->url             = ev->url;
        ctx->userAgent       = ev->userAgent;
        ctx->origin          = ev->origin;
        ctx->referer         = ev->referer;
        ctx->cookie          = ev->cookie;
        ctx->headers         = ev->headers;
        ctx->fileName        = ev->fileName;
        persistContext(*ctx);
        persistHeaders(*ctx);
        if (cancelled) return HookResult{true, ev->cancelReason()};
        return {};
    }

    /// 引擎线程侧入口：Queued 投递到主线程 + 条件变量等待（带超时）。
    /// 不用 BlockingQueuedConnection：退出时主线程停止调度会让车道线程永久卡死。
    HookResult dispatchMutableMetaHook(HookId hook, std::shared_ptr<TaskContext> const& ctx) {
        if (!scripting_ || stopping_.load(std::memory_order_acquire)) return {};
        auto* bus = scripting_->eventBus();
        if (!bus || !bus->hasListeners(hook)) return {};

        struct HookRequest {
            std::mutex              mutex;
            std::condition_variable cv;
            bool                    done{false};
            HookResult              result;
        };
        auto request = std::make_shared<HookRequest>();

        runOnGui([this, hook, ctx, request] {
            // 应用退出（stopping_）后不派发脚本钩子
            if (!stopping_.load(std::memory_order_acquire)) {
                request->result = fireMutableMetaHookMain(hook, ctx);
            }
            std::lock_guard lock(request->mutex);
            request->done = true;
            request->cv.notify_all();
        });

        // 脚本 Promise 已受 hookTimeoutMs 约束，再留 2s 往返余量；超时视为钩子未生效
        auto const       waitMs = std::chrono::milliseconds{EdmConfig::getInstance().getScriptHookTimeoutMs() + 2000};
        std::unique_lock lock(request->mutex);
        if (!request->cv.wait_for(lock, waitMs, [&] { return request->done; })) {
            EDM_LOG_DEBUG(ctx ? ctx->id : 0, "Script hook dispatch timed out (app shutting down?)");
            return {};
        }
        return request->result;
    }

    // ---- ITaskObserver 的脚本钩子实现（引擎后台线程回调） ----

    HookResult onBeforeFetchMeta(std::shared_ptr<TaskContext>& ctx) override {
        return dispatchMutableMetaHook(HookId::BeforeFetchMeta, ctx);
    }

    HookResult onAfterFetchMeta(std::shared_ptr<TaskContext>& ctx, FetchedMetaInfo const& /*meta*/) override {
        return dispatchMutableMetaHook(HookId::AfterFetchMeta, ctx);
    }

    /// 通知类钩子（引擎线程调用）：复制所需字段后排队到主线程 fire-and-forget。
    void queueNotifyHook(HookId hook, TaskContext const& ctx, std::string const& errorMsg = {}) {
        if (!scripting_) return;
        auto* bus = scripting_->eventBus();
        if (!bus || !bus->hasListeners(hook)) return;

        auto ev      = std::make_shared<TaskNotifyEvent>();
        ev->taskId   = ctx.id;
        ev->url      = ctx.url;
        ev->fileName = ctx.fileName;
        ev->errorMsg = errorMsg;

        auto* busPtr = bus;
        runOnGui([busPtr, hook, ev] { busPtr->fireNotify(hook, ev); });
    }

    /// taskProgress 通知（1Hz 定时器，主线程）：汇总全部活动任务。
    void fireProgressHooks() {
        if (!scripting_) return;
        auto* bus = scripting_->eventBus();
        if (!bus || !bus->hasListeners(HookId::TaskProgress)) return;
        if (!database_) return;

        std::set<int> ids;
        {
            std::lock_guard lock(scriptNotifyMutex_);
            ids = activeTasks_;
        }
        for (auto const id : ids) {
            auto st = dispatcher_ ? dispatcher_->getTaskState(id) : nullptr;
            if (!st) continue;
            auto ev        = std::make_shared<TaskNotifyEvent>();
            ev->taskId     = id;
            ev->downloaded = static_cast<double>(st->downloadedBytes());
            ev->total      = static_cast<double>(st->totalBytes());
            ev->speed      = st->speed();
            if (ev->total > 0) ev->percent = ev->downloaded / ev->total * 100.0;
            // url/fileName 取库中快照，避免跨线程读引擎上下文
            try {
                if (auto model = database_->getTaskById(id)) {
                    ev->url      = model->url;
                    ev->fileName = model->fileName;
                }
            } catch (std::exception const& e) {
                qWarning() << "AppService: progress snapshot for task" << id << "failed:" << e.what();
            }
            bus->fireNotify(HookId::TaskProgress, ev);
        }
    }

    /// origin/referer/cookie 回写 headers 表（脚本改写后持久化，断点续传仍生效）。
    void persistHeaders(TaskContext const& ctx) {
        if (!database_) return;
        try {
            auto header     = std::make_shared<TaskHeaderModel>();
            header->id      = ctx.id;
            header->origin  = ctx.origin.value_or("");
            header->cookie  = ctx.cookie.value_or("");
            header->referer = ctx.referer.value_or("");
            database_->insertTaskHeader(header);
        } catch (std::exception const& e) {
            qWarning() << "AppService: persist headers for task" << ctx.id << "failed:" << e.what();
        }
    }

    // ---------- 上下文构造 ----------

    /// 用数据库记录构造引擎上下文：带上该任务持久化的 header
    /// （浏览器集成写入的 origin/referer/cookie 靠这里生效），
    /// 并按任务自身记录的 useProxy 决定是否挂代理；创建/继续/重新下载都走这里，
    /// 保证"重新下载"用的是任务当初的参数，而不是当前全局设置。
    std::shared_ptr<TaskContext> makeContext(std::shared_ptr<TaskModel> const& model) {
        std::shared_ptr<TaskHeaderModel> header;
        try {
            header = database_->getTaskHeaderById(model->id);
        } catch (std::exception const& e) {
            qWarning() << "AppService: load header for task" << model->id << "failed:" << e.what();
        }

        auto configure = toTaskContext(model, header);
        if (configure && model->useProxy) {
            // 即使用户当前没配置代理服务器也照常发起（不预先拦截），
            // 失败会作为普通下载错误上报；此时按"不使用代理"处理。
            auto proxyUrl = EdmConfig::getInstance().getProxyConfig().toProxyUrl();
            if (proxyUrl.empty()) {
                configure->proxyUrl.reset();
            } else {
                configure->proxyUrl = std::move(proxyUrl);
            }
        }
        return configure;
    }

    // ---------- 派发 ----------

    /// 把上下文交给引擎（在后台线程调用）。失败时按 dropRowOnFailure 决定是否
    /// 删除刚插入的孤儿行，并回到 GUI 线程发信号通知。
    void dispatchNow(
        int                                 rowId,
        std::shared_ptr<TaskContext> const& configure,
        QString const&                      failurePrefix,
        bool                                dropRowOnFailure
    ) {
        auto created = dispatcher_ ? dispatcher_->createTask(configure)
                                   : Expected<>{makeStringError("Download engine is not initialized")};
        if (created || stopping_.load(std::memory_order_acquire)) return;

        auto const taskId = configure->id;
        auto       msg    = QString::fromStdString(created.error().message());
        runOnGui([this, taskId, rowId, failurePrefix, msg, dropRowOnFailure] {
            if (stopping_.load(std::memory_order_acquire)) return;
            if (dropRowOnFailure) {
                try {
                    database_->deleteTask(rowId);
                } catch (std::exception const& e) {
                    qWarning() << "AppService: cleanup orphan task" << rowId << "failed:" << e.what();
                }
                emit owner->taskRemoved(taskId);
            }
            emit owner->taskError(taskId, failurePrefix + msg);
        });
    }

    // ---- ITaskObserver（由引擎 worker 线程回调） ----

    void onStateChanged(std::shared_ptr<TaskContext>& ctx, TaskState oldState) override {
        if (!ctx) return;
        persistContext(*ctx);
        emit owner->taskStateChanged(ctx->id);
        notifyIfFinished(*ctx);

        // ---- 脚本通知钩子（传输阶段）----
        {
            std::lock_guard lock(scriptNotifyMutex_);
            if (ctx->state == TaskState::Running) {
                activeTasks_.insert(ctx->id);
            }
            if (oldState == TaskState::Paused && ctx->state == TaskState::Preparing) {
                resumingFlags_[ctx->id] = true;
            }
            if (isTerminalState(ctx->state)) {
                activeTasks_.erase(ctx->id);
                resumingFlags_.erase(ctx->id);
            }
        }

        if (ctx->state == TaskState::Running && oldState == TaskState::Preparing) {
            bool resuming{false};
            {
                std::lock_guard lock(scriptNotifyMutex_);
                auto            it = resumingFlags_.find(ctx->id);
                if (it != resumingFlags_.end()) {
                    resuming = it->second;
                    resumingFlags_.erase(it);
                }
            }
            queueNotifyHook(resuming ? HookId::TaskResumed : HookId::TaskStarted, *ctx);
        } else if (oldState == TaskState::Running && ctx->state == TaskState::Paused) {
            queueNotifyHook(HookId::TaskPaused, *ctx);
        }

        // ---- 终态脚本通知 ----
        if (isTerminalState(ctx->state)) {
            HookId terminalHook = HookId::TaskCanceled;
            if (ctx->state == TaskState::Finished) terminalHook = HookId::TaskCompleted;
            if (ctx->state == TaskState::Failed) terminalHook = HookId::TaskFailed;
            std::string errorMsg;
            if (ctx->state == TaskState::Failed) {
                std::lock_guard lock(scriptNotifyMutex_);
                auto            it = lastErrors_.find(ctx->id);
                if (it != lastErrors_.end()) errorMsg = it->second;
            }
            queueNotifyHook(terminalHook, *ctx, errorMsg);
        }
    }

    void onError(std::shared_ptr<TaskContext>& ctx, std::string const& error) override {
        if (!ctx) return;
        {
            std::lock_guard lock(scriptNotifyMutex_);
            lastErrors_[ctx->id] = error;
        }
        persistContext(*ctx, QString::fromStdString(error));
        emit owner->taskError(ctx->id, QString::fromStdString(error));
    }

    void onFileNameChanged(std::shared_ptr<TaskContext>& ctx) override {
        if (!ctx) return;
        persistContext(*ctx);
        emit owner->taskFileNameChanged(ctx->id);
    }

    /// 任务进入终态时发一条通知信号（托盘状态通知消费）。
    /// 用 int 传状态，避免 TaskState 未注册元类型导致跨线程队列连接失败。
    void notifyIfFinished(TaskContext const& ctx) {
        if (!isTerminalState(ctx.state)) return;

        QString errorMsg;
        if (ctx.state == TaskState::Failed) {
            // onError 先于 setState(Failed) 执行，错误文本此时已落库
            try {
                if (auto model = database_->getTaskById(ctx.id)) {
                    errorMsg = QString::fromStdString(model->errorMsg);
                }
            } catch (std::exception const& e) {
                qWarning() << "AppService: read error message for task" << ctx.id << "failed:" << e.what();
            }
        }
        emit owner->taskFinished(ctx.id, static_cast<int>(ctx.state), QString::fromStdString(ctx.fileName), errorMsg);
    }

    /// 将引擎最新上下文同步回数据库（并发安全：DownloadDatabase 自带锁；
    /// 任务可能已被删除则跳过）。DB 异常就地处理，不抛出。
    void persistContext(TaskContext const& ctx, QString const& errorMsg = {}) {
        if (!database_) return;
        try {
            auto model = database_->getTaskById(ctx.id);
            if (!model) return;
            applyContextToModel(*model, ctx);
            if (!errorMsg.isEmpty()) {
                model->errorMsg = errorMsg.toStdString();
            } else if (ctx.state != TaskState::Failed) {
                // 任务重新跑起来了（继续/重新下载）：清掉上一轮的失败信息，
                // 否则界面上会一直挂着早已过期的错误。
                model->errorMsg.clear();
            }
            model->lastTry = time_utils::nowSeconds();
            database_->insertTask(model);
        } catch (std::exception const& e) {
            qWarning() << "AppService: persist task" << ctx.id << "failed:" << e.what();
        }
    }
};

AppService::AppService(QObject* parent) : QObject(parent), impl(std::make_unique<Impl>(this)) {
    // 1Hz 进度通知定时器（脚本 taskProgress 钩子；QmlTaskListModel 的刷新定时器
    // 独立驱动 UI 轮询，两者互不影响）
    auto* progressTimer = new QTimer(this);
    progressTimer->setInterval(1000);
    connect(progressTimer, &QTimer::timeout, this, [this] { impl->fireProgressHooks(); });
    progressTimer->start();
}
AppService::~AppService() = default;

Dispatcher*       AppService::dispatcher() const { return impl->dispatcher_.get(); }
DownloadDatabase* AppService::database() const { return impl->database_.get(); }

void AppService::setScripting(script::ScriptingBootstrap* scripting) { impl->scripting_ = scripting; }
script::ScriptingBootstrap* AppService::scripting() const { return impl->scripting_; }

std::optional<script::TaskSnapshot> AppService::taskSnapshot(int taskId) const {
    if (!impl->database_) return std::nullopt;
    try {
        auto model = impl->database_->getTaskById(taskId);
        if (!model) return std::nullopt;
        return makeSnapshot(*model);
    } catch (std::exception const& e) {
        qWarning() << "AppService: task snapshot for" << taskId << "failed:" << e.what();
        return std::nullopt;
    }
}

/// 仅从 model 与调度器实时状态构建快照，不访问数据库；
/// forEachTask 持锁遍历时复用本函数，避免同线程重复加锁（EDEADLK）。
std::optional<script::TaskSnapshot> AppService::makeSnapshot(edm::TaskModel const& model) const {
    script::TaskSnapshot snap;
    snap.id          = model.id;
    snap.url         = model.url;
    snap.fileName    = model.fileName;
    snap.saveDir     = model.saveDir;
    snap.state       = model.state;
    snap.fileSize    = model.fileSize;
    snap.threadCount = model.threadCount;
    if (auto st = impl->dispatcher_->getTaskState(model.id)) {
        snap.state       = st->state();
        snap.speed       = st->speed();
        snap.downloaded  = static_cast<double>(st->downloadedBytes());
        auto const total = st->totalBytes();
        if (total >= 0) snap.fileSize = total;
    }
    return snap;
}

std::vector<script::TaskSnapshot> AppService::taskSnapshots() const {
    std::vector<script::TaskSnapshot> result;
    if (!impl->database_) return result;
    try {
        impl->database_->forEachTask([this, &result](std::shared_ptr<TaskModel> const& model) {
            if (auto snap = makeSnapshot(*model)) result.push_back(std::move(*snap));
            return true;
        });
    } catch (std::exception const& e) {
        qWarning() << "AppService: task snapshots failed:" << e.what();
    }
    return result;
}

int AppService::pauseAllTasks() {
    int affected = 0;
    for (auto const& snapshot : taskSnapshots()) {
        if (snapshot.state == TaskState::Running || snapshot.state == TaskState::Preparing) {
            if (taskAction(snapshot.id, script::TaskAction::Pause)) ++affected;
        }
    }
    return affected;
}

int AppService::resumePausedTasks() {
    int affected = 0;
    for (auto const& snapshot : taskSnapshots()) {
        if (snapshot.state == TaskState::Paused) {
            if (taskAction(snapshot.id, script::TaskAction::Resume)) ++affected;
        }
    }
    return affected;
}

bool AppService::taskAction(int taskId, script::TaskAction action) {
    Expected<> result = std::invoke([&]() -> Expected<> {
        switch (action) {
        case script::TaskAction::Pause:
            return pauseTask(taskId);
        case script::TaskAction::Resume:
            return resumeTask(taskId);
        case script::TaskAction::Cancel:
            return cancelTask(taskId);
        }
        return makeStringError("unknown task action");
    });
    return result.has_value();
}

void AppService::shutdown() {
    // 先停后台线程（排空队列），再释放调度器（任务析构会落库），最后释放数据库。
    impl->stopExecutor();
    impl->dispatcher_.reset();
    impl->database_.reset();
}

Expected<std::shared_ptr<TaskModel>> AppService::createTask(
    QString const&                    url,
    QString const&                    saveDir,
    bool                              useProxy,
    std::optional<BrowserMeta> const& meta
) {
    auto stdUrl     = url.toStdString();
    auto stdSaveDir = saveDir.toStdString();
    if (stdUrl.empty()) return makeStringError("URL is empty");

    auto& conf = EdmConfig::getInstance();

    auto model         = TaskModel::make();
    model->url         = stdUrl;
    model->bandLimit   = conf.getBandwidthLimit();
    model->threadCount = conf.getThreadCount();
    model->retryCount  = kRetryCount;
    model->firstTry    = time_utils::nowSeconds();
    model->lastTry     = model->firstTry;
    model->userAgent   = conf.getUserAgent().toStdString();
    model->saveDir     = stdSaveDir;
    model->useProxy    = useProxy; // 持久化：重新下载时据此恢复
    // 从 URL 路径推导占位文件名（在引擎解析真实文件名之前）
    model->fileName = utils::resolveFileName(stdUrl);

    // 浏览器集成上下文：自定义头、MIME、页面信息、期望大小
    if (meta) {
        if (!meta->fileName.empty()) model->fileName = meta->fileName;
        if (!meta->mimeType.empty()) model->mimeType = meta->mimeType;
        model->pageUrl   = meta->pageUrl;
        model->pageTitle = meta->pageTitle;
        if (meta->size > 0) model->fileSize = meta->size;
        if (!meta->headers.empty()) {
            if (auto buffer = glz::write_json(meta->headers)) model->customHeaders = std::move(*buffer);
        }
    }

    // ---- 脚本钩子: beforeCreateTask（主线程同步；可改写全部任务参数或取消）----
    if (impl->fireBeforeCreateTask(*model)) {
        return makeStringError("任务已被脚本取消");
    }

    // 持久化到数据库以获取有效 TaskId
    try {
        impl->database_->insertTask(model);
    } catch (std::exception const& e) {
        return makeStringError("Failed to persist task: " + std::string(e.what()));
    }

    // origin/referer/cookie 落 headers 表（makeContext 在建上下文时读取生效）
    if (meta && (!meta->referer.empty() || !meta->origin.empty() || !meta->cookie.empty())) {
        try {
            auto header     = std::make_shared<TaskHeaderModel>();
            header->id      = model->id;
            header->referer = meta->referer;
            header->origin  = meta->origin;
            header->cookie  = meta->cookie;
            impl->database_->insertTaskHeader(header);
        } catch (std::exception const& e) {
            qWarning() << "AppService: persist browser headers failed:" << e.what();
        }
    }

    // 转换为引擎配置
    auto configure = impl->makeContext(model);

    // 行先出现、派发放后台线程：元信息探测是网络请求，不阻塞 UI 线程
    emit  taskCreated(model);
    auto* implPtr = impl.get();
    impl->postDispatch([implPtr, id = model->id, configure] {
        implPtr->dispatchNow(id, configure, QStringLiteral("创建任务失败: "), /*dropRowOnFailure=*/true);
    });
    return model;
}

Expected<> AppService::redownloadTask(int taskId) {
    if (!impl->database_) return makeStringError("Database is not initialized");

    std::shared_ptr<TaskModel> model;
    try {
        model = impl->database_->getTaskById(taskId);
    } catch (std::exception const& e) {
        return makeStringError("Failed to load task: " + std::string(e.what()));
    }
    if (!model) return makeStringError("Task not found");

    auto* implPtr = impl.get();
    impl->postDispatch([implPtr, taskId, model] {
        // 1) 先摘掉引擎里的旧任务（含终态残留）。removeTask 会 join worker，
        //    必须在动临时文件之前完成，否则会和仍在写的 worker 抢文件。
        if (implPtr->dispatcher_) implPtr->dispatcher_->removeTask(taskId);

        // 2) 清掉临时文件与旧进度；最终文件保留，下载校验通过后才覆盖。
        //    临时文件族按引擎命名规则（<name>.edm / <stem>(<n>)<ext>.edm）由引擎侧清理
        downloader::removeTaskTempFiles(model->saveDir, model->fileName, taskId);

        // 3) 重置任务记录。id 保持不变：headers 行与 spdlog 日志都绑定该 id。
        model->state = TaskState::Pending;
        model->errorMsg.clear();
        model->firstTry   = time_utils::nowSeconds();
        model->lastTry    = model->firstTry;
        model->retryCount = kRetryCount;
        try {
            implPtr->database_->insertTask(model);
        } catch (std::exception const& e) {
            implPtr->reportError(
                taskId,
                QStringLiteral("重新下载失败: "),
                QStringLiteral("Failed to persist task: ") + QString::fromStdString(e.what())
            );
            return;
        }

        // 4) 重新派发：覆盖模式（下到临时文件，完成后替换同名文件）
        //    注意 dropRowOnFailure=false：任务本来就存在，派发失败只应记为失败并弹错误，
        //    不能把用户的任务从列表里删掉。
        auto configure               = implPtr->makeContext(model);
        configure->state             = TaskState::Pending;
        configure->overwriteExisting = true;
        implPtr->dispatchNow(taskId, configure, QStringLiteral("重新下载失败: "), /*dropRowOnFailure=*/false);

        implPtr->runOnGui([implPtr, taskId] {
            if (implPtr->stopping_.load(std::memory_order_acquire)) return;
            emit implPtr->owner->taskStateChanged(taskId);
        });
    });
    return {};
}

Expected<> AppService::pauseTask(int taskId) {
    if (!impl->dispatcher_) return makeStringError("Download engine is not initialized");

    auto* implPtr = impl.get();
    impl->postControl([implPtr, taskId] {
        if (auto paused = implPtr->dispatcher_->pauseTask(taskId); !paused) {
            // 任务不在引擎中（已完成被回收 / 从未派发）时无事可做，不算错误
            EDM_LOG_DEBUG(taskId, "AppService: pause ignored: {}", paused.error().message());
        }
    });
    return {};
}

Expected<> AppService::resumeTask(int taskId) {
    if (!impl->database_) return makeStringError("Database is not initialized");

    // 任务已在调度器中（本会话刚创建/恢复过）：直接交给 Dispatcher 恢复
    if (impl->dispatcher_ && impl->dispatcher_->getTaskState(taskId)) {
        auto* implPtr = impl.get();
        impl->postControl([implPtr, taskId] {
            if (auto resumed = implPtr->dispatcher_->resumeTask(taskId); !resumed) {
                implPtr->reportError(
                    taskId,
                    QStringLiteral("继续下载失败: "),
                    QString::fromStdString(resumed.error().message())
                );
            }
        });
        return {};
    }

    // 重启后任务不在调度器中：从数据库重建并派发，从 .meta 续传。
    // 不自动续传，只有用户明确点击"继续"才会恢复下载。
    std::shared_ptr<TaskModel> model;
    try {
        model = impl->database_->getTaskById(taskId);
    } catch (std::exception const& e) {
        return makeStringError("Failed to load task: " + std::string(e.what()));
    }
    if (!model) return makeStringError("Task not found");
    if (model->state == TaskState::Finished) {
        return makeStringError("任务已完成，请使用\"重新下载\"");
    }
    if (model->state == TaskState::Running) {
        // 崩溃/异常退出残留：库里写着运行中但引擎里没有，按暂停处理
        model->state = TaskState::Paused;
    }

    auto configure   = impl->makeContext(model);
    configure->state = TaskState::Paused; // Dispatcher 只允许从非 Running 状态启动
    auto* implPtr    = impl.get();
    impl->postDispatch([implPtr, id = model->id, configure] {
        implPtr->dispatchNow(id, configure, QStringLiteral("继续下载失败: "), /*dropRowOnFailure=*/false);
    });
    return {};
}

Expected<> AppService::cancelTask(int taskId) {
    if (!impl->dispatcher_) return makeStringError("Download engine is not initialized");

    auto* implPtr = impl.get();
    impl->postControl([implPtr, taskId] {
        if (auto canceled = implPtr->dispatcher_->cancelTask(taskId); !canceled) {
            implPtr
                ->reportError(taskId, QStringLiteral("取消失败: "), QString::fromStdString(canceled.error().message()));
        }
    });
    return {};
}

Expected<> AppService::updateTaskSettings(int taskId, TaskSettings const& settings, bool resumeAfterApply) {
    if (!impl->database_) return makeStringError("Database is not initialized");
    if (auto validated = validateTaskSettings(settings); !validated) return forwardError(validated.error());

    std::shared_ptr<TaskModel>       model;
    std::shared_ptr<TaskHeaderModel> header;
    try {
        model = impl->database_->getTaskById(taskId);
        if (!model) return makeStringError("Task not found");
        header = impl->database_->getTaskHeaderById(taskId);
        if (!header) header = std::make_shared<TaskHeaderModel>();
        header->id = taskId;
    } catch (std::exception const& e) {
        return makeStringError("Failed to load task: " + std::string(e.what()));
    }

    bool const targetChanged =
        model->url != settings.url || model->fileName != settings.fileName || model->saveDir != settings.saveDir;
    bool const threadsChanged = model->threadCount != settings.threadCount;

    auto liveState = impl->dispatcher_ ? impl->dispatcher_->getTaskState(taskId) : nullptr;
    // 驻留仅限 Running/Preparing：暂停等非驻留任务直接落库，恢复时由宿主重建入队
    bool const active =
        liveState && (liveState->state() == TaskState::Running || liveState->state() == TaskState::Preparing);
    if (active) {
        if (liveState->state() == TaskState::Preparing || liveState->state() == TaskState::Pending) {
            return makeStringError("任务正在准备，请稍后再试");
        }
        if (targetChanged || threadsChanged) {
            return makeStringError("活动任务不能修改下载链接、文件名、保存目录或线程数");
        }
    }

    auto persist = [&](std::shared_ptr<TaskModel> const&       current,
                       std::shared_ptr<TaskHeaderModel> const& currentHeader) {
        applyTaskSettings(*current, *currentHeader, settings);
        impl->database_->insertTask(current);
        impl->database_->insertTaskHeader(currentHeader);
    };

    if (!active) {
        auto const oldSaveDir  = model->saveDir;
        auto const oldFileName = model->fileName;
        try {
            persist(model, header);
        } catch (std::exception const& e) {
            return makeStringError("Failed to persist task: " + std::string(e.what()));
        }

        // 保存目录或文件名变更：旧临时文件族（.edm/.meta）不再匹配新目标，清理后从头下载
        if (model->saveDir != oldSaveDir || model->fileName != oldFileName) {
            downloader::removeTaskTempFiles(oldSaveDir, oldFileName, taskId);
            if (impl->dispatcher_) impl->dispatcher_->detachTask(taskId);
        } else if (auto context = impl->dispatcher_ ? impl->dispatcher_->getActiveTaskContext(taskId) : nullptr) {
            // 任务对象仍驻留于集合（准备期被暂停的收尾）：同步可编辑字段，
            // 避免恢复时使用旧参数
            auto updated = impl->makeContext(model);
            if (updated->url != context->url) context->metaInfo.reset(); // 链接变更后重新探测
            context->url       = updated->url;
            context->threads   = updated->threads;
            context->bandLimit = updated->bandLimit;
            context->userAgent = updated->userAgent;
            context->origin    = updated->origin;
            context->referer   = updated->referer;
            context->cookie    = updated->cookie;
            context->headers   = std::move(updated->headers);
            context->proxyUrl  = updated->proxyUrl;
        }

        emit taskStateChanged(taskId);
        return {};
    }

    bool const wasRunning = liveState->state() == TaskState::Running;
    auto*      implPtr    = impl.get();
    impl->postControl([implPtr, taskId, settings, resumeAfterApply, wasRunning] {
        if (wasRunning) {
            if (auto paused = implPtr->dispatcher_->pauseTask(taskId); !paused) {
                implPtr->reportError(
                    taskId,
                    QStringLiteral("保存任务设置失败: "),
                    QString::fromStdString(paused.error().message())
                );
                return;
            }
        }

        try {
            auto model = implPtr->database_->getTaskById(taskId);
            if (!model) {
                implPtr->reportError(taskId, QStringLiteral("保存任务设置失败: "), QStringLiteral("Task not found"));
                return;
            }
            auto header = implPtr->database_->getTaskHeaderById(taskId);
            if (!header) header = std::make_shared<TaskHeaderModel>();
            header->id = taskId;

            applyTaskSettings(*model, *header, settings);
            implPtr->database_->insertTask(model);
            implPtr->database_->insertTaskHeader(header);

            auto context = implPtr->dispatcher_->getActiveTaskContext(taskId);
            if (context) {
                auto updated       = implPtr->makeContext(model);
                context->bandLimit = updated->bandLimit;
                context->userAgent = updated->userAgent;
                context->origin    = updated->origin;
                context->referer   = updated->referer;
                context->cookie    = updated->cookie;
                context->headers   = std::move(updated->headers);
                context->proxyUrl  = updated->proxyUrl;
                implPtr->persistContext(*context);
                implPtr->persistHeaders(*context);
            }

            if (resumeAfterApply && wasRunning) {
                // 暂停即弹出引擎：恢复走宿主重建路径，按新配置重新入队
                if (auto resumed = implPtr->owner->resumeTask(taskId); !resumed) {
                    implPtr->reportError(
                        taskId,
                        QStringLiteral("继续下载失败: "),
                        QString::fromStdString(resumed.error().message())
                    );
                }
            }
        } catch (std::exception const& e) {
            implPtr->reportError(taskId, QStringLiteral("保存任务设置失败: "), QString::fromStdString(e.what()));
            return;
        }

        implPtr->runOnGui([implPtr, taskId] {
            if (implPtr->stopping_.load(std::memory_order_acquire)) return;
            emit implPtr->owner->taskStateChanged(taskId);
        });
    });
    return {};
}

Expected<> AppService::deleteTask(int taskId, bool deleteFiles) { return deleteTasks({taskId}, deleteFiles); }

Expected<> AppService::deleteAllTasks(bool deleteFiles) {
    if (!impl->database_) return makeStringError("Database is not initialized");

    std::vector<int> taskIds;
    try {
        impl->database_->forEachTask([&taskIds](std::shared_ptr<TaskModel> const& model) {
            taskIds.push_back(model->id);
            return true;
        });
    } catch (std::exception const& e) {
        return makeStringError("Failed to load tasks: " + std::string(e.what()));
    }
    return deleteTasks(taskIds, deleteFiles);
}

Expected<> AppService::deleteTasks(std::vector<int> const& taskIds, bool deleteFiles) {
    if (!impl->database_) return makeStringError("Database is not initialized");
    if (taskIds.empty()) return {};

    auto* implPtr = impl.get();
    impl->postControl([implPtr, taskIds, deleteFiles] {
        for (int taskId : taskIds) {
            // 先摘除引擎中的任务（best-effort 取消并 join worker），再动磁盘与数据库
            if (implPtr->dispatcher_) implPtr->dispatcher_->removeTask(taskId);

            if (deleteFiles) {
                try {
                    auto model = implPtr->database_->getTaskById(taskId);
                    if (model) {
                        // 最终文件按 fileName 定位；临时文件族由引擎侧按命名规则清理
                        QFile::remove(
                            QString::fromStdString(model->saveDir) + u'/' + QString::fromStdString(model->fileName)
                        );
                        downloader::removeTaskTempFiles(model->saveDir, model->fileName, taskId);
                    }
                } catch (std::exception const& e) {
                    implPtr->reportError(taskId, QStringLiteral("删除文件失败: "), QString::fromStdString(e.what()));
                    continue;
                }
            }

            bool removed{false};
            try {
                removed = implPtr->database_->deleteTask(taskId);
            } catch (std::exception const& e) {
                implPtr->reportError(taskId, QStringLiteral("删除任务失败: "), QString::fromStdString(e.what()));
                continue;
            }
            if (!removed) {
                implPtr->reportError(
                    taskId,
                    QStringLiteral("删除任务失败: "),
                    QStringLiteral("Task not found in database")
                );
                continue;
            }

            TaskLoggerManager::removeAndDeleteLog(taskId);
            implPtr->runOnGui([implPtr, taskId] {
                if (implPtr->stopping_.load(std::memory_order_acquire)) return;
                // 脚本通知：taskRemoved
                if (implPtr->scripting_) {
                    auto* bus = implPtr->scripting_->eventBus();
                    if (bus && bus->hasListeners(HookId::TaskRemoved)) {
                        auto ev    = std::make_shared<TaskNotifyEvent>();
                        ev->taskId = taskId;
                        bus->fireNotify(HookId::TaskRemoved, ev);
                    }
                }
                emit implPtr->owner->taskRemoved(taskId);
            });
        }
    });
    return {};
}

std::shared_ptr<downloader::DownloadState> AppService::taskState(int taskId) const {
    if (!impl->dispatcher_) return nullptr;
    return impl->dispatcher_->getTaskState(taskId);
}

void AppService::updateSpeeds() {
    if (impl->dispatcher_) impl->dispatcher_->updateAllSpeeds();
}

} // namespace edm
