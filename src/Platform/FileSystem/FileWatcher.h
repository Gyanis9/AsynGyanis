/**
 * @file FileWatcher.h
 * @brief 文件变更监听器抽象接口与平台实现工厂
 * @author Gyanis
 * @date 2026-09-10
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Platform/Platform.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace AsynGyanis::Platform
{
    /**
     * @brief 文件变更事件类型
     */
    enum class FileChangeType : std::uint8_t
    {
        Modified,    ///< 文件内容被修改
        Created,     ///< 文件被创建或原子替换后落位
        Deleted,     ///< 文件被删除
        Moved,       ///< 文件被移动或重命名（源路径）
        NeedsRescan, ///< 事件队列/缓冲区溢出，本监视周期内有事件被内核丢弃且不知丢了哪些：
                     ///< 附带的路径是被监视的路径（目录或文件）而不是某个具体变更，消费方要据此重新扫描该路径，
                     ///< 不能按「某个文件变了」去理解（新成员只能追加在末尾，取值会被序列化）
    };

    /**
     * @brief 文件变更回调函数类型
     * @param filePath 发生变更的文件绝对路径；changeType 为 NeedsRescan 时是被监视的路径（目录或文件）
     * @param changeType 变更事件类型
     * @note 路径文本一律是 UTF-8（与 addWatch 收的那份同一刻度），拿它去比对配置里的路径才是对得上的
     * @note 回调在监听线程上执行，实现方不得在回调内阻塞过久或直接销毁监听器
     */
    using FileChangeCallback = std::function<void(std::string_view filePath, FileChangeType changeType)>;

    /**
     * @brief 文件变更监听器抽象接口
     *
     * @details 屏蔽 Linux inotify 与 Windows ReadDirectoryChangesW 的差异，
     *          上层（如配置热加载）只依赖本接口。
     * @note 通过 create() 获取当前平台实例；实例不可拷贝与移动，
     *       析构前需保证已调用 stop()（各实现的析构函数会自行停止）。
     */
    class ASYN_PLATFORM_API FileWatcher
    {
    public:
        /**
         * @brief 创建当前平台对应的监听器实现
         * @return std::unique_ptr<FileWatcher> Linux 返回 InotifyFileWatcher，
         *         Windows 返回 Win32FileWatcher
         * @throws std::runtime_error 平台原生监听句柄初始化失败
         */
        static std::unique_ptr<FileWatcher> create();

        virtual ~FileWatcher() = default;

        FileWatcher(const FileWatcher &) = delete;

        FileWatcher &operator=(const FileWatcher &) = delete;

        FileWatcher(FileWatcher &&) = delete;

        FileWatcher &operator=(FileWatcher &&) = delete;

        /**
         * @brief 启动监听线程
         * @return true 监听线程已运行（重复调用同样返回 true）
         * @return false 底层句柄无效或线程创建失败
         */
        virtual bool start() = 0;

        /**
         * @brief 停止监听线程并等待其完全退出
         */
        virtual void stop() = 0;

        /**
         * @brief 添加要监听的文件或目录
         * @param path 文件或目录路径（UTF-8 文本；POSIX 上就是原生字节序列），内部统一转为绝对路径
         * @param recursive 是否递归监听子目录，仅对目录有效
         * @return true 添加成功或已在监听集合中
         * @return false 路径无法解析或原生监听注册失败
         * @note 注册失败（最常见的是路径当时还不存在）仍会留下一条待挂登记：目录之后出现时，
         *       监听线程按秒节的复查会把它挂上并开始派发事件。热加载一类「服务比配置目录先起来」
         *       的用法依赖这条，因此它不随 false 一起消失；要收回它只能显式 removeWatch（两平台同口径）。
         * @note 这段字节的编码刻度是 UTF-8，不是本地代码页：Windows 上按代码页解释会把
         *       「文档」看成另一个名字（该目录既挂不上也摘不掉）。addWatch 与 removeWatch 要成对，
         *       回调报回来的路径也按这一刻度给出。
         */
        virtual bool addWatch(std::string_view path, bool recursive = false) = 0;

        /**
         * @brief 移除指定路径的监听
         * @param path 之前添加过的文件或目录路径，编码刻度与当时 addWatch 给的那份一致（UTF-8）
         * @return true 移除成功，或撤掉的是一条尚未成立的待挂登记
         * @return false 该路径既不在监听集合中，也没有等着补挂的登记
         */
        virtual bool removeWatch(std::string_view path) = 0;

        /**
         * @brief 设置文件变更回调
         * @param callback 回调函数对象，可在监听运行期间安全替换
         */
        virtual void setCallback(FileChangeCallback callback) = 0;

        /**
         * @brief 查询监听线程是否正在运行
         * @return true 正在运行
         * @return false 未启动或已停止
         */
        [[nodiscard]] virtual bool isRunning() const noexcept = 0;

        /**
         * @brief 设置同一文件连续事件的防抖间隔
         * @details 由基类统一实现，两侧平台实现共用同一份防抖状态。
         * @param interval 防抖间隔，间隔内的重复事件被丢弃；非正值表示不防抖
         * @note 可在监听运行期间调用：间隔用原子量存取，不受「防抖表只归监听线程」那条约定限制
         */
        void setDebounceInterval(std::chrono::milliseconds interval) noexcept;

        /**
         * @brief 用户回调抛出后，被监听侧就地收下的条数
         *
         * @details 回调是消费方注册的代码（配置热加载就走这条路），它抛出既不该带走监听线程
         *          ——线程体抛穿就是 std::terminate——也不该丢掉同一批里其余的通知。
         *          计数是这里唯一可用的上报出口：Platform 在 Base 之下（Base 依赖 Platform），
         *          监听侧没有日志通路可调用，所以「报过」这件事只能由调用方主动读。
         * @return std::uint64_t 累计条数
         */
        [[nodiscard]] std::uint64_t failedCallbackCount() const noexcept;

    protected:
        /**
         * @brief 构造函数仅供平台实现类调用
         */
        FileWatcher() = default;

        /**
         * @brief 判断某路径的本次变更是否应当派发
         * @details 实现「同一路径在防抖窗口内只触发一次」的公共语义，并在防抖表规模有上限时
         *          按「最久未触发」淘汰旧记录，避免递归监听大目录树时无界增长。
         * @param filePath 发生变更的文件绝对路径
         * @return true 需要派发回调
         * @return false 仍在防抖窗口内，应当丢弃
         * @note 仅供监听线程调用：防抖表不做并发保护，各实现只在自己的读取线程内调用本方法
         */
        [[nodiscard]] bool shouldDispatchChange(const std::string &filePath);

        /**
         * @brief 调用一次用户回调，把它的抛出就地收下并计数
         *
         * @details 两侧平台实现共用这一份兜底：回调调用点各自写 try 就会漂移，
         *          而漏掉的那处不是「少一条日志」——监听线程是 jthread 的线程体，
         *          抛穿出去整个进程没。空回调按「未注册」处理，不算失败。
         * @param callback 待调用的回调快照（调用方在自己的锁里取好，本函数不再取锁）
         * @param filePath 变更路径；changeType 为 NeedsRescan 时是被监视的路径（目录或文件）
         * @param changeType 变更事件类型
         */
        void notifyChange(const FileChangeCallback &callback, std::string_view filePath, FileChangeType changeType) noexcept;

        /// 用户回调抛出的累计条数，见 failedCallbackCount()
        std::atomic<std::uint64_t> m_failedCallbackCount{0};

        /// 防抖间隔（毫秒）。用原子量存取：setDebounceInterval() 允许在监听运行期间调用，
        /// 而读它的监听线程与写它的调用线程之间没有任何锁（防抖表本身只归监听线程）
        std::atomic<std::int64_t> m_debounceIntervalMilliseconds{100};

        /**
         * @brief 一条路径的上次触发时间；同时挂在防抖序表里，淘汰时按「最近触发」定序
         * @details 序表与索引表是一对：序表（m_recentDebouncedPaths）表头最新，用来 O(1) 找到
         *          「最久没触发的」那条来挤掉；索引表（m_lastEventTime）负责 O(1) 判断某路径还在
         *          不在窗口内。两表必须同增同删，否则淘汰会删掉索引里不存在的键、或留下指向已摘
         *          节点的迭代器——这正是表满时先 splice 到表头再插入的原因（见 shouldDispatchChange()）。
         * @note 只在监听线程上访问：两张表都没有锁，跨线程读写会读到搬移中的迭代器
         */
        struct DebounceRecord
        {
            std::string                           path;       ///< 触发过事件的路径
            std::chrono::steady_clock::time_point lastTime{}; ///< 上一次派发出去的时刻
        };

        /// 防抖序表：越靠表头越新触发，超出上限时从表尾挤掉
        std::list<DebounceRecord> m_recentDebouncedPaths;
        /// 路径 → 序表节点的索引，让「查这条是否还在窗口内」保持 O(1)
        std::unordered_map<std::string, std::list<DebounceRecord>::iterator> m_lastEventTime;

    private:
        /// 防抖时间戳表最多跟踪的路径数，超出后清理已过期记录
        static constexpr std::size_t kMaximumDebouncedPaths = 4096;
    };
} // namespace AsynGyanis::Platform
