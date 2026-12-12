// FileWatcher 单元测试：工厂创建、生命周期、事件回调与防抖
#include "Platform/FileSystem/FileWatcher.h"

#include "Platform/FileSystem/FileSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ExpectedAssertions.h"
#include "PlatformTestSupport.h"

namespace AsynGyanis::Platform
{
    namespace
    {
        /**
         * @brief 线程安全的事件记录器，收集监听回调上报的路径与类型
         * @details 记录器跑在监听线程的回调里：它每次拿锁做多少工作，直接决定监听线程多久回来取
         *          下一批通知。因此「出现过哪些文件名」与「有没有重扫信号」都在 record() 里增量维护，
         *          查询只做查表而不是重建整份索引——否则轮询侧会把锁占满，监听线程卡在回调里不再排空
         *          通知缓冲，缓冲区一溢出就静默丢事件，用例于是把「自己拖慢了被测方」测成平台缺陷。
         */
        class FileWatchRecorder
        {
        public:
            /**
             * @brief 作为回调主体记录一次事件
             * @param filePath 变更文件路径
             * @param changeType 变更类型
             */
            void record(const std::string_view filePath, const FileChangeType changeType)
            {
                std::lock_guard lock(m_mutex);
                m_events.emplace_back(std::string(filePath), changeType);
                m_distinctNames.insert(std::string(fileNameOf(filePath)));
                m_sawRescanEvent = m_sawRescanEvent || changeType == FileChangeType::NeedsRescan;
            }

            /**
             * @brief 当前已记录的事件数量
             * @return std::size_t 事件条数
             */
            [[nodiscard]] std::size_t eventCount() const
            {
                std::lock_guard lock(m_mutex);
                return m_events.size();
            }

            /**
             * @brief 是否记录过指定文件名对应的事件
             * @param fileName 文件名（不含目录）
             * @return true 至少有一条事件的路径以该文件名结尾
             */
            [[nodiscard]] bool sawFileNamed(const std::string &fileName) const
            {
                std::lock_guard lock(m_mutex);
                for (const auto &[filePath, changeType]: m_events)
                {
                    (void) changeType;
                    if (filePath.size() >= fileName.size() && filePath.compare(filePath.size() - fileName.size(), fileName.size(), fileName) == 0)
                    {
                        return true;
                    }
                }
                return false;
            }

            /**
             * @brief 是否记录过指定文件名与指定类型的事件
             * @param fileName 文件名（不含目录）
             * @param changeType 事件类型
             * @return true 至少有一条同名的该类型事件
             */
            [[nodiscard]] bool sawFileNamedWithType(const std::string &fileName, const FileChangeType changeType) const
            {
                std::lock_guard lock(m_mutex);
                for (const auto &[filePath, recordedType]: m_events)
                {
                    if (recordedType == changeType && fileNameOf(filePath) == fileName)
                    {
                        return true;
                    }
                }
                return false;
            }

            /**
             * @brief 是否记录过以指定后缀结尾的路径
             * @param suffix 待匹配的路径后缀（含分隔符）
             * @return true 至少有一条事件的完整路径以它结尾
             */
            [[nodiscard]] bool sawPathEndingWith(const std::string_view suffix) const
            {
                std::lock_guard lock(m_mutex);
                for (const auto &[filePath, changeType]: m_events)
                {
                    (void) changeType;
                    if (filePath.size() >= suffix.size() && filePath.compare(filePath.size() - suffix.size(), suffix.size(), suffix) == 0)
                    {
                        return true;
                    }
                }
                return false;
            }

            /**
             * @brief 统计指向指定文件名的回调条数
             * @param fileName 文件名（不含目录）
             * @param changeType 只统计这一类事件；nullopt 表示不限类型
             * @return std::size_t 符合条件的事件条数
             */
            [[nodiscard]] std::size_t eventCountForFile(const std::string &fileName, const std::optional<FileChangeType> changeType = std::nullopt) const
            {
                std::lock_guard lock(m_mutex);
                std::size_t     count = 0;
                for (const auto &[filePath, recordedType]: m_events)
                {
                    if (fileNameOf(filePath) == fileName && (!changeType.has_value() || recordedType == *changeType))
                    {
                        ++count;
                    }
                }
                return count;
            }

            /**
             * @brief 统计这批文件名里有多少一条事件都没出现过
             * @param fileNames 文件名（不含目录）列表
             * @return std::size_t 完全没出现过的文件名个数
             */
            [[nodiscard]] std::size_t missingFileCount(const std::vector<std::string> &fileNames) const
            {
                const std::lock_guard lock(m_mutex);
                std::size_t           missingCount = 0;
                for (const std::string &fileName: fileNames)
                {
                    if (!m_distinctNames.contains(fileName))
                    {
                        ++missingCount;
                    }
                }
                return missingCount;
            }

            /**
             * @brief 是否收到过「事件被丢弃、需要重扫该目录」的信号
             * @return true 至少有一条 NeedsRescan 事件
             */
            [[nodiscard]] bool sawRescan() const
            {
                const std::lock_guard lock(m_mutex);
                return m_sawRescanEvent;
            }

            /**
             * @brief 指定文件名的第一条事件所报告的完整路径
             * @details 递归覆盖与撤销那两条用例要比对的是「回调给的整条路径」，只看文件名看不出编码：
             *          路径带着本地代码页的字节回去时，文件名照样对得上，而调用方拿它去和配置里那段
             *          UTF-8 文本比对永远对不上
             * @param fileName 文件名（不含目录）
             * @return std::optional<std::string> 没有该文件名的记录时为空
             */
            [[nodiscard]] std::optional<std::string> firstPathNamed(const std::string &fileName) const
            {
                const std::lock_guard lock(m_mutex);
                for (const auto &[filePath, changeType]: m_events)
                {
                    (void) changeType;
                    if (fileNameOf(filePath) == fileName)
                    {
                        return filePath;
                    }
                }
                return std::nullopt;
            }

        private:
            /**
             * @brief 取事件路径的文件名部分
             * @param filePath 回调给出的完整路径
             * @return std::string_view 最后一个分隔符之后的内容；不含分隔符时返回整条路径
             */
            [[nodiscard]] static std::string_view fileNameOf(const std::string_view filePath)
            {
                const std::size_t separator = filePath.find_last_of("\\/");
                return separator == std::string_view::npos ? filePath : filePath.substr(separator + 1);
            }

            mutable std::mutex                                  m_mutex;                 ///< 保护事件列表
            std::vector<std::pair<std::string, FileChangeType>> m_events;                ///< 已记录事件
            std::unordered_set<std::string>                     m_distinctNames;         ///< 出现过事件的文件名，record() 增量维护
            bool                                                m_sawRescanEvent{false}; ///< 是否出现过 NeedsRescan
        };

        /**
         * @brief 多线程同时往一个目录里灌长文件名，构造「生产比消费快」的突发
         * @details 单线程逐个写的速率低于监听端排空的速度，永远灌不满缓冲区，因此溢出条件只能靠并发写
         *          凑出来。文件名刻意加长：每条通知按 UTF-16 名字长度占缓冲，长名让同等字节数装下更少条。
         * @param directory 目标临时目录
         * @param fileCount 要写的文件条数
         * @param threadCount 并发写入的线程数
         * @return std::vector<std::string> 确实写成功的文件名（写失败的那些文件根本不存在，不该有事件）
         */
        std::vector<std::string> floodDirectory(const TestSupport::TemporaryDirectory &directory, const std::size_t fileCount, const std::size_t threadCount)
        {
            std::vector<std::string> fileNames;
            fileNames.reserve(fileCount);
            for (std::size_t index = 0; index < fileCount; ++index)
            {
                fileNames.push_back("flood-" + std::string(40, 'x') + '-' + std::to_string(index) + ".tmp");
            }

            // 灌入必须全部发生完才谈得上「有没有漏」：线程组放在内层作用域里，出作用域即 join
            std::mutex               writtenNamesMutex;
            std::vector<std::string> writtenNames;
            writtenNames.reserve(fileCount);
            {
                std::vector<std::jthread> floodThreads;
                floodThreads.reserve(threadCount);
                for (std::size_t workerIndex = 0; workerIndex < threadCount; ++workerIndex)
                {
                    floodThreads.emplace_back(
                            [&fileNames, &directory, &writtenNames, &writtenNamesMutex, workerIndex, threadCount]
                            {
                                std::vector<std::string> locallyWritten;
                                for (std::size_t index = workerIndex; index < fileNames.size(); index += threadCount)
                                {
                                    if (directory.writeFile(fileNames[index], "x"))
                                    {
                                        locallyWritten.push_back(fileNames[index]);
                                    }
                                }
                                const std::lock_guard lock(writtenNamesMutex);
                                writtenNames.insert(writtenNames.end(), locallyWritten.begin(), locallyWritten.end());
                            });
                }
            }
            return writtenNames;
        }

        /**
         * @brief 反复执行一次写动作，直到监听回调观察到结果或时限到点
         * @param write 每轮执行的写动作；轮次会让内容变化，才能触发新事件
         * @param observed 观察条件
         * @param timeout 总时限
         * @return true 条件在时限内成立
         * @details 文件监听的武装没有公开读数：在武装前写的那一次会丢。把「睡到大致武装完」换成
         *          「写到听见为止」：听见一次即停，没听见就换内容再写。
         */
        bool writeUntilObserved(const std::function<void(int)> &write, const std::function<bool()> &observed, const std::chrono::milliseconds timeout)
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            for (int round = 0; std::chrono::steady_clock::now() < deadline; ++round)
            {
                if (observed())
                {
                    return true;
                }
                write(round);
                if (TestSupport::waitForCondition(observed, std::chrono::milliseconds{200}))
                {
                    return true;
                }
            }
            return observed();
        }
    } // namespace

    TEST(FileWatcher, CreateReturnsInstanceForCurrentPlatform)
    {
        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();

        ASSERT_NE(watcher, nullptr);
        EXPECT_FALSE(watcher->isRunning());
    }

    TEST(FileWatcher, StartAndStopToggleRunningState)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Lifecycle");
        const std::unique_ptr<FileWatcher>    watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        EXPECT_TRUE(watcher->start());
        EXPECT_TRUE(watcher->isRunning());

        // 重复启动应保持运行状态并返回成功
        EXPECT_TRUE(watcher->start());
        EXPECT_TRUE(watcher->isRunning());

        watcher->stop();
        EXPECT_FALSE(watcher->isRunning());

        // 未运行时停止应安全返回
        EXPECT_NO_THROW(watcher->stop());
    }

    TEST(FileWatcher, ModifyingWatchedFileTriggersCallback)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Modify");
        ASSERT_TRUE(temporaryDirectory.writeFile("watched.yaml", "value: 1\n"));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        ASSERT_TRUE(watcher->start());

        // 监听就绪没有公开读数：改内容重写到听见为止
        const bool receivedEvent = writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeFile("watched.yaml", "value: " + std::to_string(round + 2) + "\n")); },
                                                      [&recorder] { return recorder.sawFileNamed("watched.yaml"); }, std::chrono::seconds(3));

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "未收到 watched.yaml 的变更回调";
    }

    TEST(FileWatcher, CreatingNewFileInWatchedDirectoryTriggersCallback)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Create");

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        ASSERT_TRUE(watcher->start());

        // 监听就绪没有公开读数：改内容重写到听见为止
        const bool receivedEvent = writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeFile("brand-new.yaml", "fresh: " + std::to_string(round) + "\n")); },
                                                      [&recorder] { return recorder.sawFileNamed("brand-new.yaml"); }, std::chrono::seconds(3));

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "未收到新建文件的变更回调";
    }

    TEST(FileWatcher, RemovedWatchStopsDeliveringCallbacks)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Remove");
        const std::unique_ptr<FileWatcher>    watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        EXPECT_TRUE(watcher->removeWatch(temporaryDirectory.path().string()));
        EXPECT_FALSE(watcher->removeWatch(temporaryDirectory.path().string()));

        ASSERT_TRUE(watcher->start());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        ASSERT_TRUE(temporaryDirectory.writeFile("ignored.yaml", "ignored: true\n"));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        watcher->stop();

        EXPECT_EQ(recorder.eventCount(), 0U);
    }

    /**
     * @brief 钉住：原子保存（写临时文件再改名覆盖）落位时报 Created，两侧平台同一口径
     * @details 枚举把 Created 定义成「文件被创建或原子替换后落位」，Linux 的 IN_MOVED_TO 正是这一条。
     *          Windows 曾把 FILE_ACTION_RENAMED_NEW_NAME 映射成 Modified：同一个部署动作在两台机器上
     *          给出不同类型，按 Created 分支的消费方与「新建目录要补挂监视」的自愈判据在 Windows 上
     *          都走不到（下一条用例钉的正是那个漏挂）。
     */
    TEST(FileWatcher, AtomicSaveByRenameReportsCreated)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_AtomicSave");
        ASSERT_TRUE(temporaryDirectory.writeFile("config.yaml", "value: 1\n"));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        ASSERT_TRUE(watcher->start());

        ASSERT_TRUE(temporaryDirectory.writeFile("config.yaml.tmp", "value: 2\n"));
        std::error_code renameError;
        std::filesystem::rename(temporaryDirectory.path() / "config.yaml.tmp", temporaryDirectory.path() / "config.yaml", renameError);
        ASSERT_FALSE(static_cast<bool>(renameError)) << "改名覆盖失败：" << renameError.message();

        const bool sawCreated = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamedWithType("config.yaml", FileChangeType::Created); }, 3000);

        watcher->stop();
        EXPECT_TRUE(sawCreated) << "改名落位没有按「原子替换后落位」报出 Created，两侧口径不一致";
    }

    /**
     * @brief 钉住：整目录改名进入递归监视范围之后，它内部的变更要能上报
     * @details 递归监视是「每个目录各一条监视」，新出现的目录必须补挂，否则把一整个配置子目录移进
     *          监视树之后，它内部的变更永久不上报。补挂的判据只看 Created：Linux 由 IN_MOVED_TO 给出，
     *          Windows 的改名落位当时被映射成 Modified，于是这条补挂根本不触发。全程不重新 addWatch，
     *          走的就是调用方以为「递归监视会自动跟上」的那条路。
     */
    TEST(FileWatcher, DirectoryMovedIntoRecursiveWatchIsCovered)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_MoveInto");
        // 监视树与「等着被移进来」的目录都在临时目录里：改名不跨文件系统
        ASSERT_TRUE(temporaryDirectory.writeNestedFile("tree/keep.yaml", "kept: true\n"));
        ASSERT_TRUE(temporaryDirectory.writeNestedFile("outside/arriving/seed.yaml", "seed: true\n"));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch((temporaryDirectory.path() / "tree").string(), true));
        ASSERT_TRUE(watcher->start());

        std::error_code renameError;
        std::filesystem::rename(temporaryDirectory.path() / "outside" / "arriving", temporaryDirectory.path() / "tree" / "arrived", renameError);
        ASSERT_FALSE(static_cast<bool>(renameError)) << "把目录移进监视树失败：" << renameError.message();

        // 补挂要处理完改名通知才发生，时机由监视线程决定：每半秒再写一次，最迟几轮之内必有一次落在补挂之后
        bool covered = false;
        for (int attempt = 0; attempt < 12 && !covered; ++attempt)
        {
            ASSERT_TRUE(temporaryDirectory.writeNestedFile("tree/arrived/deep.yaml", "deep: true\n"));
            covered = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("deep.yaml"); }, 500);
        }

        watcher->stop();
        EXPECT_TRUE(covered) << "移进递归树的目录没有补挂监视：它内部的变更从此不再上报";
    }

    /**
     * @brief 钉住：撤销一条递归监视之后，它不会被自愈逻辑悄悄加回来
     * @details 递归根另存了一份清单，供「目录被删掉后又回来」时补挂监视用。撤销一条递归监视时
     *          若只清监视表、不清这份清单，下一拍自愈就会把它重新挂上：removeWatch() 明明返回了
     *          true，句柄却重开、回调照旧派发——等于把调用方的显式撤销否决掉。
     *          等待时长刻意跨过至少一个自愈节拍，否则这条用例只在「恰好没到点」时才有意义。
     */
    TEST(FileWatcher, RemovedRecursiveRootStaysRemovedAcrossSelfHealTicks)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_RemoveRecursive");
        const std::unique_ptr<FileWatcher>    watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string(), true));
        EXPECT_TRUE(watcher->removeWatch(temporaryDirectory.path().string()));

        ASSERT_TRUE(watcher->start());
        // 跨过至少一个自愈节拍：清单没被摘掉的话，正是这一刻把监视悄悄挂回来
        std::this_thread::sleep_for(std::chrono::milliseconds(2200));
        ASSERT_TRUE(temporaryDirectory.writeFile("should_be_ignored.yaml", "ignored: true"));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        watcher->stop();

        EXPECT_EQ(recorder.eventCount(), 0U) << "撤销掉的递归监视被自愈逻辑重新挂上了，回调仍在派发";
    }

    /**
     * @brief 钉住：撤销一条递归监视要把整棵子树的活监视一起停掉
     * @details 两个后端都会给枚举出来的子目录各挂一份原生监视。只摘被点名的那一条时，子目录
     *          那份照旧工作：调用方拿到 true 却仍在收事件，原生句柄与 watch 也一直被占（那棵树
     *          删不掉、卷卸不掉），反复挂撤还会耗尽 inotify 的配额，之后整个实例再也挂不上监视。
     * @note 两个子目录都在 addWatch 之前建好：事后新建的走的是另一条补挂路径，与控制步骤不同源
     *       就没有对照意义。控制步骤先证明子树确实在被监视，否则「没有新事件」会在监视根本没挂上
     *       时装成通过。
     */
    TEST(FileWatcher, RemovingRecursiveRootAlsoStopsLiveSubDirectoryWatches)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_RemoveSubtree");
        const std::unique_ptr<FileWatcher>    watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        const std::filesystem::path controlDirectory  = temporaryDirectory.path() / "watched-sub";
        const std::filesystem::path measuredDirectory = temporaryDirectory.path() / "dropped-sub";
        std::filesystem::create_directories(controlDirectory);
        std::filesystem::create_directories(measuredDirectory);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string(), true));
        ASSERT_TRUE(watcher->start());

        const auto writeFileInto = [](const std::filesystem::path &directory, const std::string &fileName)
        {
            std::ofstream sink(directory / fileName, std::ios::binary);
            sink << "value: true\n";
        };

        // 对照：子目录里的写入必须真的报上来，否则下面那条「没有新事件」是空转。
        // 递归监视的武装没有公开读数：写到听见为止
        const bool sawControl = writeUntilObserved([&](int) { writeFileInto(controlDirectory, "control.yaml"); }, [&recorder] { return recorder.sawFileNamed("control.yaml"); },
                                                   std::chrono::seconds(3));
        ASSERT_TRUE(sawControl) << "递归监视没挂到子目录上，本用例失去对照";

        EXPECT_TRUE(watcher->removeWatch(temporaryDirectory.path().string()));

        // 跨过至少一个自愈节拍：子树那份若还留在补挂清单里，正是这一刻把它挂回来
        std::this_thread::sleep_for(std::chrono::milliseconds(2200));
        writeFileInto(measuredDirectory, "should_be_ignored.yaml");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        watcher->stop();

        // 判据只看「有没有报出这个文件名」，不比事件条数：控制步骤那一次写入会陆续补报
        // （close/attrib 之类），拿条数作差就是在赌它已经报完
        EXPECT_FALSE(recorder.sawFileNamed("should_be_ignored.yaml")) << "撤销递归根之后，子目录那份活监视仍在派发回调";
    }

#if ASYN_PLATFORM_LINUX
    /**
     * @brief 钉住（Linux）：被监视目录改名走开之后在同一路径重建，再注册一次要真的挂上新目录
     * @details inotify 对「被监视目录本身被改名」只发 IN_MOVE_SELF、不发 IN_IGNORED，内核仍持有该
     *          wd，于是映射不会自己消失；随后的 addWatch(原路径) 撞上「已经看过这个路径」这条去重、
     *          返回 true 却不注册，原地重建的同名目录里的变更从此永久丢失。这里刻意不调
     *          removeWatch，走的就是调用方以为「重复注册是幂等的」那条路。
     * @note 只在 Linux 编译：Windows 上同一形状（改名走开再原地重建）由另一条修法解决——监视条目按
     *       父目录报出的旧名/新名配对换键跟随目录，重建出的同名目录再交给按秒节拍的自愈补挂，
     *       钉住它的是本文件里 Windows 专属的那条同名用例。
     */
    TEST(FileWatcher, ReaddedWatchAfterRenameTracksTheNewDirectory)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_RenameReadd");
        const std::string                     watchedPath = temporaryDirectory.path().string();

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(watchedPath));
        ASSERT_TRUE(watcher->start());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        // 把整个被监视目录改名走开，再在原路径上建一个同名新目录（全程不 stop、不 removeWatch）
        const std::filesystem::path movedAwayPath = temporaryDirectory.path().parent_path() / (temporaryDirectory.path().filename().string() + ".moved");
        std::error_code             renameError;
        std::filesystem::rename(temporaryDirectory.path(), movedAwayPath, renameError);
        ASSERT_FALSE(static_cast<bool>(renameError)) << "改名走开失败：" << renameError.message();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        ASSERT_TRUE(std::filesystem::create_directories(temporaryDirectory.path()));

        ASSERT_TRUE(watcher->addWatch(watchedPath)) << "重复注册本身要成功（它应当挂的是新目录）";
        std::this_thread::sleep_for(std::chrono::milliseconds(1600));

        ASSERT_TRUE(temporaryDirectory.writeFile("after_rename.yaml", "back: true\n"));
        const bool receivedEvent = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("after_rename.yaml"); }, 3000);

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "改名走开后在同一原路径重建的目录没被重新监视，其内部变更永久丢失";

        // 改名走开的那份留在临时目录的兄弟位置上，用例自建自清：不留残留给下一次运行
        std::error_code cleanupError;
        static_cast<void>(std::filesystem::remove_all(movedAwayPath, cleanupError));
    }

    /**
     * @brief 钉住（Linux）：被内核摘除监视之后，同一路径还能重新挂上监视
     * @details 目录被删时内核自动摘 watch 并补一条 IN_IGNORED。实现若不跟着清映射，重建出来的同名
     *          目录会在 addWatch() 里被「路径已在表里」挡下（该分支直接返回 true，看不出失败），
     *          此后这个目录的事件永久丢失——「配置目录被删掉再放回来」正好撞在这条路径上
     */
    TEST(FileWatcher, RecreatedDirectoryCanBeWatchedAgain)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Recreate");
        const std::string                     watchedPath = temporaryDirectory.path().string();

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(watchedPath));
        ASSERT_TRUE(watcher->start());

        // 删掉被监视的目录：内核摘掉 watch 并补一条 IN_IGNORED（此刻本端应当把映射清掉）
        std::error_code removeError;
        static_cast<void>(std::filesystem::remove_all(temporaryDirectory.path(), removeError));
        ASSERT_FALSE(removeError) << "删除被监视目录失败：" << removeError.message();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        // 重建同名目录并重新挂监视：没清映射时这一步是空操作（被 contains 挡下）
        ASSERT_TRUE(std::filesystem::create_directories(temporaryDirectory.path()));
        ASSERT_TRUE(watcher->addWatch(watchedPath));

        // 监听重新武装没有公开读数：改内容重写到听见为止
        const bool receivedEvent = writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeFile("reborn.yaml", "back: " + std::to_string(round) + "\n")); },
                                                      [&recorder] { return recorder.sawFileNamed("reborn.yaml"); }, std::chrono::seconds(3));

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "重建出来的目录收不到事件：监视没挂上（IN_IGNORED 之后映射没清）";
    }

    /**
     * @brief 钉住（Linux）：被监视的单个文件换掉 inode 之后，框架要自己把监视补回来
     * @details inotify 的 watch 挂在 inode 上：文件被删除、或被原子保存换成新 inode 时内核发
     *          IN_IGNORED 并摘掉它，本端随之清掉映射。调用方只监视这个文件（父目录不在监听集合里），
     *          没有任何人会再为这个路径调 addWatch，重建出来的同名文件从此不再上报——「热加载单个
     *          配置文件」正落在这一条上。自愈节拍按秒补挂，这里每 500ms 重写一次，最迟几拍内必有一
     *          次写入落在补挂之后
     */
    TEST(FileWatcher, ReplacedWatchedFileIsRearmed)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_FileRearm");
        ASSERT_TRUE(temporaryDirectory.writeFile("single.yaml", "value: 1\n"));
        const std::string watchedFilePath = (temporaryDirectory.path() / "single.yaml").string();

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(watchedFilePath));
        ASSERT_TRUE(watcher->start());

        // 先确认单文件监视挂得上：这一步红了就别去怪后面的补挂。武装没有公开读数，写到听见为止
        const bool firstEventArrived =
                writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeFile("single.yaml", "value: " + std::to_string(round + 2) + "\n")); },
                                   [&recorder] { return recorder.eventCountForFile("single.yaml", FileChangeType::Modified) > 0; }, std::chrono::seconds(3));
        ASSERT_TRUE(firstEventArrived) << "监视单个文件本身就没有效果，补挂的判据无从谈起";

        std::error_code removeError;
        static_cast<void>(std::filesystem::remove(watchedFilePath, removeError));
        ASSERT_FALSE(removeError) << "删除被监视文件失败：" << removeError.message();
        // 留出时间让 IN_DELETE_SELF 与随后补发的 IN_IGNORED 被处理掉：映射没清时补挂会被「路径已在表里」挡下
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        // 判据只数 Modified：删除自身留下一条 Deleted，把它算进来就等于「监视失效也能通过」
        const std::size_t modifiedCountBeforeReplacement = recorder.eventCountForFile("single.yaml", FileChangeType::Modified);

        bool rearmed = false;
        for (int attempt = 0; attempt < 12 && !rearmed; ++attempt)
        {
            ASSERT_TRUE(temporaryDirectory.writeFile("single.yaml", "value: 3\n"));
            rearmed = TestSupport::waitForCondition([&recorder, modifiedCountBeforeReplacement]()
                                                    { return recorder.eventCountForFile("single.yaml", FileChangeType::Modified) > modifiedCountBeforeReplacement; }, 500);
        }

        watcher->stop();
        EXPECT_TRUE(rearmed) << "换掉 inode 之后这个文件再也上报不了变更：失效的单文件监视没人补挂";
    }
#endif

    /**
     * @brief 钉住：空路径不会被退化成「监视进程落脚的当前工作目录」
     * @details 围栏性质的一条：absolute 对空路径这一步就判错，addWatch 因此返回 false，本层不需要
     *          再加一道解码判据。顺带记两条实测——非法 UTF-8（GBK 的「文档」即 CE C4 BC FE）不会被
     *          MultiByteToWideChar(CP_UTF8) 报错，它把非法字节替换成 U+FFFD，于是解出一个不存在的名字，
     *          注册在 CreateFileW 那一步自然失败；POSIX 的原生刻度就是字节，没有「解不开」这条路。
     */
    TEST(FileWatcher, AddWatchRejectsAnEmptyPathInsteadOfWatchingTheWorkingDirectory)
    {
#if !ASYN_PLATFORM_WIN32
        GTEST_SKIP() << "只有 Windows 侧存在「把这段字节解释成另一个名字」这条路：POSIX 的原生刻度就是字节";
#else
        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_EmptyPath");
        // 参照形状：同一台监视器接合法 UTF-8 时必须成功，否则「返回 false」测的是监视器坏了
        ASSERT_TRUE(watcher->addWatch(FileSystem::utf8FromPath(temporaryDirectory.path())));

        EXPECT_FALSE(watcher->addWatch("")) << "空路径被当成「相对于当前目录」挂上了，监视对象换成了进程落脚的地方";
        EXPECT_FALSE(watcher->removeWatch("")) << "既然没挂上，也不该留下能摘掉的东西（那一步会去摘 CWD 那条）";
        EXPECT_TRUE(watcher->removeWatch(FileSystem::utf8FromPath(temporaryDirectory.path()))) << "上一步的拒绝不该把合法那条监视一起弄坏";
        watcher->stop();
#endif
    }

    TEST(FileWatcher, AddWatchOnMissingDirectoryFails)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Missing");
        const std::filesystem::path           missingDirectory = temporaryDirectory.path() / "not_created";

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        EXPECT_FALSE(watcher->addWatch(missingDirectory.string()));
    }

    /**
     * @brief 钉住：当场报失败的 addWatch 留下一条待挂登记，目录之后出现时由框架自己挂上
     * @details 登记清单写在原生注册之前，失败时不回退——这是有意为之（服务比配置目录先起来的场景靠它），
     *          但 `addWatch` 返回 false 让这件事在契约上完全看不见。本用例把这条真实行为钉成契约的一部分，
     *          并且两平台必须给同一种结果（Windows 此前也这样做，只是没人钉）。全程不再调第二次 addWatch。
     */
    TEST(FileWatcher, AddWatchOnMissingDirectoryAttachesAfterTheDirectoryAppears)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_PendingInterest");
        const std::filesystem::path           missingDirectory = temporaryDirectory.path() / "not_created";

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_FALSE(watcher->addWatch(missingDirectory.string())) << "目录不在时这条注册就该当场报失败";

        ASSERT_TRUE(std::filesystem::create_directories(missingDirectory));
        ASSERT_TRUE(watcher->start());
        std::this_thread::sleep_for(std::chrono::milliseconds(2200)); // 跨过至少两个自愈节拍

        ASSERT_TRUE(temporaryDirectory.writeNestedFile("not_created/late.yaml", "attached: true\n"));
        const bool attachedLater = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("late.yaml"); }, 3000);

        watcher->stop();
        EXPECT_TRUE(attachedLater) << "待挂登记没起作用：目录后来出现也没人替这条路径补挂监视";
    }

    /**
     * @brief 钉住：removeWatch 要能收回那条尚未成立的待挂登记
     * @details 光看 `removeWatch` 的返回值，「没在监听」与「登记过但还没成立」是同一个 false；于是撤销
     *          掉不了那份意图，事件会在目录出现之后的某个时刻突然开始流过来，而调用方以为自己已经撤干净了。
     *          与上一条用例配成一对：登记是真的会留下，撤销也必须真的能收回来。
     */
    TEST(FileWatcher, RemoveWatchRevokesAPendingRegistration)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_RevokePending");
        const std::filesystem::path           missingDirectory = temporaryDirectory.path() / "not_created";

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_FALSE(watcher->addWatch(missingDirectory.string()));
        EXPECT_TRUE(watcher->removeWatch(missingDirectory.string())) << "撤销该承认「收回了一条待挂登记」——它确实动过状态，只是没在监听";

        ASSERT_TRUE(std::filesystem::create_directories(missingDirectory));
        ASSERT_TRUE(watcher->start());
        std::this_thread::sleep_for(std::chrono::milliseconds(2200)); // 跨过至少两个自愈节拍

        ASSERT_TRUE(temporaryDirectory.writeNestedFile("not_created/late.yaml", "surprise: true\n"));
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));

        const std::size_t reportedEventCount = recorder.eventCount();
        watcher->stop();
        EXPECT_EQ(reportedEventCount, 0U) << "被撤销过的 addWatch 后来自己开始派发事件：调用方拿到的「撤销成功」成了一句空话";
    }

    TEST(FileWatcher, AddingSameDirectoryTwiceIsIdempotent)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Duplicate");
        const std::unique_ptr<FileWatcher>    watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        EXPECT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        EXPECT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
    }

    TEST(FileWatcher, TrailingSeparatorAndPlainPathAreTheSameWatchKey)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_TrailingSeparator");
        const std::unique_ptr<FileWatcher>    watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        std::string withSeparator = temporaryDirectory.path().string();
        if (withSeparator.empty() || withSeparator.back() != std::filesystem::path::preferred_separator)
        {
            withSeparator.push_back(std::filesystem::path::preferred_separator);
        }

        ASSERT_TRUE(watcher->addWatch(withSeparator)) << "带尾分隔符的注册本身要成功";
        EXPECT_TRUE(watcher->removeWatch(temporaryDirectory.path().string())) << "同一个目录换一种写法就撤不掉了：监视会继续派发";

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        EXPECT_TRUE(watcher->removeWatch(withSeparator)) << "反向写法同样要能撤掉";
    }

    /**
     * @brief 钉住（POSIX）：同一条目录路径写成带点段与不带点段是同一个监视键
     * @details inotify 按目录本身登记监视，两种写法不该变成两套键：removeWatch 只摘得掉其中
     *          一套时，另一套继续派发事件。Windows 的绝对路径由 GetFullPathName 折叠点段，
     *          这种写法差异到不了监听键，因此只在 POSIX 上判。
     */
    TEST(FileWatcher, DotSegmentSpellingIsTheSameWatchKey)
    {
#if ASYN_PLATFORM_WIN32
        GTEST_SKIP() << "Windows 的绝对路径已由 GetFullPathName 折叠点段，构造不出两种键";
#else
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_DotSegment");
        const std::unique_ptr<FileWatcher>    watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        const std::string dottedPath = (temporaryDirectory.path() / ".").string();
        ASSERT_NE(dottedPath, temporaryDirectory.path().string()) << "path 拼接把点段折掉了，这条用例测不到监听键";

        ASSERT_TRUE(watcher->addWatch(dottedPath)) << "带点段的注册本身要成功";
        EXPECT_TRUE(watcher->removeWatch(temporaryDirectory.path().string())) << "同一个目录换一种写法就撤不掉了：监视会继续派发";

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        EXPECT_TRUE(watcher->removeWatch(dottedPath)) << "反向写法同样要能撤掉";
#endif
    }

    TEST(FileWatcher, RejectsAnEmptyPathOnEveryPlatform)
    {
        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        EXPECT_FALSE(watcher->addWatch("")) << "空路径被当成当前目录挂上了监视";
        EXPECT_FALSE(watcher->removeWatch("")) << "没挂上的空路径不该留下可撤销的东西";
    }

    /**
     * @brief 钉住：监听目录里的改名，源路径要按 Moved 报出，两平台同一口径
     * @details 枚举把 Moved 定义成「移动或改名的源路径」。Windows 的 RENAMED_OLD_NAME 已是
     *          Moved，Linux 的 IN_MOVED_FROM 曾归进 Deleted；同一次改名在两侧给出不同类型，
     *          按类型分派的消费方（配置下线动作）在 Linux 上就只能借 Deleted 猜。
     */
    TEST(FileWatcher, RenamingAFileReportsMovedForTheSourcePath)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_RenameSource");
        ASSERT_TRUE(temporaryDirectory.writeFile("before.yaml", "value: 1\n"));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        ASSERT_TRUE(watcher->start());
        // 先让监视武装起来：往同目录写一份对照文件并等它被报出（改名类型判据只认 before.yaml）
        const bool watchArmed = writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeFile("arming.yaml", "arming: " + std::to_string(round) + "\n")); },
                                                   [&recorder] { return recorder.sawFileNamed("arming.yaml"); }, std::chrono::seconds(3));
        ASSERT_TRUE(watchArmed) << "监视没有武装起来：改名判据无从谈起";

        std::error_code renameError;
        std::filesystem::rename(temporaryDirectory.path() / "before.yaml", temporaryDirectory.path() / "after.yaml", renameError);
        ASSERT_FALSE(static_cast<bool>(renameError)) << "改名失败：" << renameError.message();

        const bool sawMovedSource = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamedWithType("before.yaml", FileChangeType::Moved); }, 3000);
        watcher->stop();
        EXPECT_TRUE(sawMovedSource) << "改名的源路径没有按 Moved 报出：Linux 归成了 Deleted，与枚举契约和 Windows 不一致";
    }

    /**
     * @brief 钉住（POSIX）：被监视的单个文件被改名走开时，旧路径要按 Moved 报一次
     * @details 单文件监视只会收到监视目标自身的事件，改名时是 IN_MOVE_SELF 且不带名字。
     *          实现若只摘映射不派发，热加载单文件的消费方永远收不到这次下线。
     * @note 只在 POSIX 编译：Windows 只能监视目录，单文件改名由父目录报出的旧名字事件覆盖。
     */
    TEST(FileWatcher, RenamingASinglyWatchedFileReportsMoved)
    {
#if ASYN_PLATFORM_WIN32
        GTEST_SKIP() << "Windows 只能监视目录：单文件改名由父目录的旧名字事件报出";
#else
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_SingleFileRename");
        ASSERT_TRUE(temporaryDirectory.writeFile("watched.yaml", "value: 1\n"));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch((temporaryDirectory.path() / "watched.yaml").string()));
        ASSERT_TRUE(watcher->start());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        std::error_code renameError;
        std::filesystem::rename(temporaryDirectory.path() / "watched.yaml", temporaryDirectory.path() / "renamed.yaml", renameError);
        ASSERT_FALSE(static_cast<bool>(renameError)) << "改名失败：" << renameError.message();

        const bool sawMoved = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamedWithType("watched.yaml", FileChangeType::Moved); }, 3000);

        watcher->stop();
        EXPECT_TRUE(sawMoved) << "单文件被改名走开没有按 Moved 报出：消费方永远收不到这次下线";
#endif
    }

    TEST(FileWatcher, DebounceIntervalSuppressesRapidRepeatedChanges)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Debounce");
        ASSERT_TRUE(temporaryDirectory.writeFile("debounced.yaml", "round: 1\n"));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::seconds(30));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        ASSERT_TRUE(watcher->start());

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        ASSERT_TRUE(temporaryDirectory.writeFile("debounced.yaml", "round: 2\n"));
        ASSERT_TRUE(TestSupport::waitForCondition([&recorder]() { return recorder.eventCount() >= 1; }, 3000));

        // 防抖窗口内继续改写，不应产生第二条事件
        ASSERT_TRUE(temporaryDirectory.writeFile("debounced.yaml", "round: 3\n"));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        watcher->stop();

        EXPECT_EQ(recorder.eventCount(), 1U);
    }

    TEST(FileWatcher, RecursiveWatchRegistersSubDirectories)
    {
        TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Recursive");
        std::error_code                 error;
        std::filesystem::create_directories(temporaryDirectory.path() / "sub", error);
        ASSERT_FALSE(error);

        std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string(), true));
        ASSERT_TRUE(watcher->start());

        // 递归武装没有公开读数：改内容重写到子目录里的文件被报出
        const bool receivedEvent = writeUntilObserved(
                [&](int round)
                {
                    std::ofstream subFile(temporaryDirectory.path() / "sub" / "nested.yaml");
                    subFile << "nested: " << round << "\n";
                },
                [&recorder] { return recorder.sawFileNamed("nested.yaml"); }, std::chrono::seconds(3));

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "递归监听未能覆盖子目录中的文件";
    }

    /**
     * @brief 钉住：递归根的名字落在本地代码页之外时，子目录一样要被覆盖，回调也要报回 UTF-8
     * @details Windows 上把一段 UTF-8 文本直接交给 std::filesystem，它按本地代码页解释这些字节
     *          （实测 ACP 936 下「文档」被解成 U+93C2 U+56E6 U+6B22，即同一段字节的 GBK 读法），于是
     *          「这目录是不是目录」查不出来、整棵树的枚举被跳过，而 addWatch 照旧返回 true。反方向
     *          `path::string()` 给出的是代码页字节而不是 UTF-8，名字代码页装不下时它直接抛出。
     * @note 对照步骤（根目录里的文件必须有事件）刻意在被测步骤之前跑：少了它，「子目录没事件」测到的
     *       可能只是这条监视压根没挂上。
     */
    TEST(FileWatcher, RecursiveWatchCoversSubDirectoriesUnderNonAsciiName)
    {
        TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_NonAsciiRecursive");
        // 名字用转义写：用例要钉的是「交给文件系统的那段字节是 UTF-8」，不该依赖源文件编码
        const std::string           nonAsciiNameUtf8  = "\xE6\x96\x87\xE4\xBB\xB6";
        const std::filesystem::path nonAsciiDirectory = temporaryDirectory.path() / FileSystem::pathFromUtf8(nonAsciiNameUtf8);
        std::error_code             createError;
        std::filesystem::create_directories(nonAsciiDirectory / "sub", createError);
        ASSERT_FALSE(createError) << createError.message();

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        // 交给监视器的是调用方手里那段 UTF-8 文本（配置读来的、URI 解出来的都是这种形态）
        ASSERT_TRUE(watcher->addWatch(FileSystem::utf8FromPath(nonAsciiDirectory), true));
        ASSERT_TRUE(watcher->start());
        // 武装没有公开读数：先写到根目录的对照文件被报出为止
        const bool sawRootEvent = writeUntilObserved(
                [&](int round)
                {
                    std::ofstream topLevelFile(nonAsciiDirectory / "top.yaml");
                    topLevelFile << "top: " << round << "\n";
                },
                [&recorder] { return recorder.sawFileNamed("top.yaml"); }, std::chrono::seconds(3));
        EXPECT_TRUE(sawRootEvent) << "根目录里的文件没有事件，这条用例的对照步骤不成立";

        {
            std::ofstream nestedFile(nonAsciiDirectory / "sub" / "nested.yaml");
            nestedFile << "nested: true\n";
        }
        const bool sawNestedEvent = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("nested.yaml"); }, 3000);

        std::optional<std::string> nestedEventPath;
        if (sawNestedEvent)
        {
            nestedEventPath = recorder.firstPathNamed("nested.yaml");
        }
        watcher->stop();

        EXPECT_TRUE(sawNestedEvent) << "递归根的名字是中文时，子目录里的变更没有上报：注册函数按本地代码页"
                                       "去解释那段 UTF-8 字节，递归枚举整段被跳过，而 addWatch 仍返回 true";
        ASSERT_HAS_VALUE(nestedEventPath);
        EXPECT_NE(nestedEventPath->find(nonAsciiNameUtf8), std::string::npos) << "回调报回的整条路径不是 UTF-8（实测Windows 上带中文的名字经 path::string() 会得到 GBK "
                                                                                 "字节）：文件名对得上没用的，调用方拿这段字节去和配置里的路径比对永远对不上";
    }

    /**
     * @brief 钉住：撤销一条中文目录下的子监视要真的摘掉它
     * @details 登记表以 UTF-8 文本为键，而事件路径由宽字符名字按 UTF-8 转出来。注册时若把宽路径经
     *          本地代码页转回窄串，表里存的就是另一种编码的键：调用方按 UTF-8 给的同一个路径摘不掉它，
     *          返回 false 不说，事件还会一直流过来。
     */
    TEST(FileWatcher, RemoveWatchOnNonAsciiSubDirectoryStopsDelivery)
    {
        TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_NonAsciiRemove");
        const std::string               nonAsciiNameUtf8  = "\xE6\x96\x87\xE4\xBB\xB6";
        const std::filesystem::path     nonAsciiDirectory = temporaryDirectory.path() / FileSystem::pathFromUtf8(nonAsciiNameUtf8);
        std::error_code                 createError;
        std::filesystem::create_directories(nonAsciiDirectory / "sub", createError);
        ASSERT_FALSE(createError) << createError.message();

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(FileSystem::utf8FromPath(nonAsciiDirectory), true));
        ASSERT_TRUE(watcher->start());
        // 递归武装没有公开读数：改内容重写到子目录里的第一份文件被报出
        const bool sawFirstEvent = writeUntilObserved(
                [&](int round)
                {
                    std::ofstream nestedFile(nonAsciiDirectory / "sub" / "first.yaml");
                    nestedFile << "first: " << round << "\n";
                },
                [&recorder] { return recorder.sawFileNamed("first.yaml"); }, std::chrono::seconds(3));
        EXPECT_TRUE(sawFirstEvent) << "子目录没被覆盖，撤销这一步就没有可撤销的东西";

        EXPECT_TRUE(watcher->removeWatch(FileSystem::utf8FromPath(nonAsciiDirectory / "sub"))) << "按 UTF-8 报出的子目录路径摘不掉那条监视：登记表里存的键是本地代码页的字节";

        // 判据取「第二个文件名没出现过」而不是「事件总数不再增长」：往子目录里写东西，父目录那条监视
        // 会报出子目录本身的一条 Modified，那一条与被撤销的监视无关，摘掉它也不该消失
        {
            std::ofstream secondFile(nonAsciiDirectory / "sub" / "second.yaml");
            secondFile << "second: true\n";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        watcher->stop();

        EXPECT_FALSE(recorder.sawFileNamed("second.yaml")) << "撤销之后事件仍在流过来";
    }

    /**
     * @brief 钉住：把一条已注册的目录升级成递归，要真的挂上先就存在的子目录
     * @details 两个后端的注册函数都是「先记递归根，再查这条路径是否已注册，已注册就当场返回 true」，
     *          于是枚举子目录那一步被跳过：调用方两次 addWatch 都拿到 true，子目录却一个都没挂上，
     *          里面的变更永久丢失。自愈也救不了——它只复查清单上已有的路径，枚举不到的目录它不认识。
     * @note 断言是正向的（事件必须报上来），因此「递归压根没挂上」只会让它红，不会假绿。
     */
    TEST(FileWatcher, PromotingAnExistingWatchToRecursiveCoversPreExistingSubDirectories)
    {
        TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_PromoteRecursive");
        std::error_code                 error;
        std::filesystem::create_directories(temporaryDirectory.path() / "nested", error);
        ASSERT_FALSE(error);

        std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        // 先按非递归注册，再对同一条路径要递归——第二次调用才是「把这条监视升级」的意图
        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string(), false));
        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string(), true));
        ASSERT_TRUE(watcher->start());

        // 升级后的递归武装没有公开读数：改内容重写到子目录里的文件被报出
        const bool receivedEvent = writeUntilObserved(
                [&](int round)
                {
                    std::ofstream promotedFile(temporaryDirectory.path() / "nested" / "promoted.yaml");
                    promotedFile << "promoted: " << round << "\n";
                },
                [&recorder] { return recorder.sawFileNamed("promoted.yaml"); }, std::chrono::seconds(3));

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "addWatch 第二次要递归时被「已注册」挡回，先就存在的子目录成了监听盲区";
    }

    /**
     * @brief 递归监听开始之后新建的子目录也要被覆盖
     * @details 每个目录各自一条监视（Win32 上是一条 ReadDirectoryChangesW），新建的子目录不补挂
     *          就永远收不到它内部的变更。inotify 侧早就有这条补挂，Win32 侧此前只在注册那一刻
     *          递归一遍，之后新建的目录成了监听盲区
     */
    TEST(FileWatcher, RecursiveWatchCoversSubDirectoriesCreatedLater)
    {
        TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_LateSubDirectory");

        std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string(), true));
        ASSERT_TRUE(watcher->start());

        // 递归武装没有公开读数：先在根目录写到对照文件被报出，再建子目录
        const bool watchArmed = writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeFile("arming.yaml", "arming: " + std::to_string(round) + "\n")); },
                                                   [&recorder] { return recorder.sawFileNamed("arming.yaml"); }, std::chrono::seconds(3));
        ASSERT_TRUE(watchArmed) << "递归监视没有武装起来：后面的补挂判据无从谈起";

        // 监听已经在跑：此刻新建子目录，框架要自己把它补进监听集合
        std::error_code error;
        std::filesystem::create_directories(temporaryDirectory.path() / "late", error);
        ASSERT_FALSE(error);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        {
            std::ofstream lateFile(temporaryDirectory.path() / "late" / "late.yaml");
            lateFile << "late: true\n";
        }

        const bool receivedEvent = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("late.yaml"); }, 3000);

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "递归监听开始之后新建的子目录没有被补挂监视";
    }

    /**
     * @brief 递归根被整个换掉（删除后重建）时框架自己把监视补回来
     * @details 部署工具常把整个配置目录删掉再放回来。根上的监听随句柄/内核状态失效，而重建后的
     *          目录没有人会再调 addWatch——实现按秒节拍复查递归根并补挂，这条用例不重新注册、
     *          只等自愈，钉住的就是这条自愈路径
     */
    TEST(FileWatcher, RecursiveRootIsRewatchedAfterDirectoryIsReplaced)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_ReplaceRoot");
        const std::string                     watchedPath = temporaryDirectory.path().string();

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(watchedPath, /*recursive=*/true));
        ASSERT_TRUE(watcher->start());

        // 武装没有公开读数：先写到根目录的对照文件被报出，再换掉整个目录
        ASSERT_TRUE(writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeFile("arming.yaml", "arming: " + std::to_string(round) + "\n")); },
                                       [&recorder] { return recorder.sawFileNamed("arming.yaml"); }, std::chrono::seconds(3)))
                << "递归监视没有武装起来";

        // 把整个目录换掉：删掉再重建，不重新 addWatch
        std::error_code removeError;
        static_cast<void>(std::filesystem::remove_all(temporaryDirectory.path(), removeError));
        ASSERT_FALSE(removeError) << "删除被监视目录失败：" << removeError.message();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        ASSERT_TRUE(std::filesystem::create_directories(temporaryDirectory.path()));

        // 等自愈复查（1 秒节拍）把根重新挂上
        std::this_thread::sleep_for(std::chrono::milliseconds(1600));

        ASSERT_TRUE(temporaryDirectory.writeFile("replaced.yaml", "back: true\n"));

        const bool receivedEvent = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("replaced.yaml"); }, 3000);

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "换掉重建的递归根没有被补挂监视：它内部的变更此后永久丢失";
    }

    /**
     * @brief 钉住：非递归的目录监视在目录被换掉之后同样要由自愈补挂
     * @details 自愈清单收的是「调用方请求过的每条路径」，不只是递归监视覆盖到的那些：目录被删掉再放回时
     *          旧监视随句柄失效，而重建出来的目录没有人会再调 addWatch，它内部的变更从此不上报。
     *          全程不重新注册、只等自愈节拍，两平台必须给出同一种可靠性。
     */
    TEST(FileWatcher, NonRecursiveWatchIsRewatchedAfterDirectoryIsReplaced)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_ReplacePlain");
        const std::filesystem::path           watchedDirectory = temporaryDirectory.path() / "plain";
        ASSERT_TRUE(std::filesystem::create_directories(watchedDirectory));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(watchedDirectory.string(), /*recursive=*/false));
        ASSERT_TRUE(watcher->start());

        // 武装没有公开读数：写到目录里的对照文件被报出再换掉目录
        ASSERT_TRUE(writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeNestedFile("plain/arming.yaml", "arming: " + std::to_string(round) + "\n")); },
                                       [&recorder] { return recorder.sawFileNamed("arming.yaml"); }, std::chrono::seconds(3)))
                << "非递归监视没有武装起来";

        std::error_code removeError;
        static_cast<void>(std::filesystem::remove_all(watchedDirectory, removeError));
        ASSERT_FALSE(removeError) << "删除被监视目录失败：" << removeError.message();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        ASSERT_TRUE(std::filesystem::create_directories(watchedDirectory));

        // 跨过至少一个自愈节拍（1 秒）：这条用例考的就是「没有人重新注册时框架自己补不补」
        std::this_thread::sleep_for(std::chrono::milliseconds(1600));
        ASSERT_TRUE(temporaryDirectory.writeNestedFile("plain/inside.yaml", "back: true\n"));

        const bool receivedEvent = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("inside.yaml"); }, 3000);

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "换掉重建的非递归监视没有被补挂：它内部的变更此后永久丢失";
    }

    /**
     * @brief 钉住：自愈补挂不该把「只要一层的请求」悄悄扩成递归监视
     * @details 补挂走的是框架内部那条注册通道，它带着「这一项属于某条递归监视枚举出来的一项」这个标记；
     *          标记若对两类来源一律给真，调用方点名但 `recursive=false` 的那条就会进递归覆盖集——此后
     *          它下面的新子目录被自动补挂，要一层的调用方拿到整棵树（句柄数与事件量都翻倍，而配置目录
     *          往往正是靠「只看这一层」才不被临时子目录的噪音搅动）。
     * @note 判据要能证伪，所以两侧各放一个对照：`second.yaml`（直接写在本目录）证明补挂后的监视仍然活着，
     *       `deep.yaml`（写在补挂之后新建的子目录里）则必须始终看不见。只断言「没收到」会在监视根本没挂上
     *       时假绿。
     */
    TEST(FileWatcher, SelfHealedNonRecursiveWatchDoesNotGrowIntoRecursiveCoverage)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_SelfHealLevel");
        const std::filesystem::path           watchedDirectory = temporaryDirectory.path() / "plain";
        ASSERT_TRUE(std::filesystem::create_directories(watchedDirectory));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(watchedDirectory.string(), /*recursive=*/false));
        ASSERT_TRUE(watcher->start());

        // 武装没有公开读数：写到目录里的对照文件被报出再换掉目录
        ASSERT_TRUE(writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeNestedFile("plain/arming.yaml", "arming: " + std::to_string(round) + "\n")); },
                                       [&recorder] { return recorder.sawFileNamed("arming.yaml"); }, std::chrono::seconds(3)))
                << "非递归监视没有武装起来";

        // 换掉被监视的目录，逼出自愈补挂（这条触发路径由 NonRecursiveWatchIsRewatchedAfterDirectoryIsReplaced
        // 单独钉着；这里只借它把「补挂之后」的状态造出来）
        std::error_code removeError;
        static_cast<void>(std::filesystem::remove_all(watchedDirectory, removeError));
        ASSERT_FALSE(removeError) << "删除被监视目录失败：" << removeError.message();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        ASSERT_TRUE(std::filesystem::create_directories(watchedDirectory));

        std::this_thread::sleep_for(std::chrono::milliseconds(1600)); // 至少跨过一个自愈节拍
        ASSERT_TRUE(temporaryDirectory.writeNestedFile("plain/first.yaml", "rearmed: true\n"));
        const bool isRearmed = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("first.yaml"); }, 3000);
        ASSERT_TRUE(isRearmed) << "补挂没发生，后面的判据都是空转";

        // 补挂之后再建子目录，并等它的 Created 通知被处理完再往里写文件：覆盖集被污染时，正是这条
        // 通知把子目录自动挂成递归监视的——不等这一步就写文件，两次变更会落进同一批通知，那批处理完
        // 才补挂，深那条就来不及报上来，用例就成了赌打包时机
        const std::filesystem::path subDirectory = watchedDirectory / "nested";
        ASSERT_TRUE(std::filesystem::create_directories(subDirectory));
        const bool sawSubDirectoryCreation = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("nested"); }, 3000);
        ASSERT_TRUE(sawSubDirectoryCreation) << "子目录的建立没被报上来：本目录的监视在补挂后已经失效";

        ASSERT_TRUE(temporaryDirectory.writeNestedFile("plain/nested/deep.yaml", "leaked: true\n"));
        ASSERT_TRUE(temporaryDirectory.writeNestedFile("plain/second.yaml", "control: true\n"));

        const bool sawControl = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("second.yaml"); }, 3000);
        // 再多等一拍：自动补挂若走的是自愈那条路，它的时间点在本节拍之后
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));

        watcher->stop();
        EXPECT_TRUE(sawControl) << "补挂后的监视没活着，下面的「看不见子目录」就成了假绿";
        EXPECT_FALSE(recorder.sawFileNamed("deep.yaml")) << "子目录里的变更报了上来：这条只要一层的请求被自愈补挂悄悄扩成了递归监视";
    }

#if ASYN_PLATFORM_WIN32
    /**
     * @brief 钉住（Windows）：指向普通文件的 addWatch 当场报失败，且不挡住该路径后来的目录监视
     * @details CreateFileW 带着 FILE_FLAG_BACKUP_SEMANTICS 打开普通文件是成功的，拒的是随后的
     *          ReadDirectoryChangesW。首次投递失败后条目若照样登记，它既不进等待集也没有人会再给它
     *          投递一次，于是永久占住这个路径：同一路径换成真目录后，addWatch 被「已在监听集合」挡下
     *          并返回 true，调用方以为监视成立而事件永久收不到。
     * @note 只在 Windows 编译：inotify 支持直接监视普通文件，那条路上这一步本就是成功路径。
     */
    TEST(FileWatcher, AddWatchOnOrdinaryFileFailsWithoutBlockingThePath)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_OrdinaryFile");
        ASSERT_TRUE(temporaryDirectory.writeFile("not-a-directory.txt", "plain file"));
        const std::filesystem::path targetPath = temporaryDirectory.path() / "not-a-directory.txt";

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        EXPECT_FALSE(watcher->addWatch(targetPath.string())) << "普通文件不是可监视的目录，要当场报失败";

        // 同一路径换成真目录：先前那次失败的注册不得留下任何占位，这条监视必须挂得上。
        // 中间刻意不调 removeWatch——那条撤销恰好会把僵尸条目清掉，也就测不出「挡住路径」这半边
        std::error_code removeError;
        std::filesystem::remove(targetPath, removeError);
        ASSERT_FALSE(static_cast<bool>(removeError)) << "删除占位文件失败：" << removeError.message();
        ASSERT_TRUE(std::filesystem::create_directories(targetPath));

        ASSERT_TRUE(watcher->addWatch(targetPath.string(), true));
        ASSERT_TRUE(watcher->start());

        // 武装没有公开读数：改内容重写到目录里的探针文件被报出
        const bool receivedEvent = writeUntilObserved(
                [&](int round)
                {
                    std::ofstream probeFile(targetPath / "inside.yaml");
                    probeFile << "inside: " << round;
                },
                [&recorder] { return recorder.sawFileNamed("inside.yaml"); }, std::chrono::seconds(3));

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "先前那次失败的注册挡住了这个目录，换成功后事件永久丢失";
    }

    /**
     * @brief 钉住（Windows）：子目录被改名走开再原地重建，框架自己把监视补回新目录
     * @details 子目录自己那条监视的句柄会跟着目录一起搬走：条目既不会读失败也不会自己消失，只会按
     *          注册时的旧前缀派发（派发出去的路径指向的位置上坐着的是另一个新目录），并且占住这个
     *          键，使原地重建出来的同名目录在 addWatch 的去重分支上被挡下。全程不再调 addWatch，
     *          钉的就是框架自己收尾：按父目录报出的旧名字摘掉陈旧条目，再由自愈补挂新目录。
     * @note 只在 Windows 编译：本用例的形状依赖「目录句柄跟随改名」这条 NTFS 行为。Linux 侧同型
     *       缺陷（改名走开后重复注册不生效）由 ReaddedWatchAfterRenameTracksTheNewDirectory 钉住。
     */
    TEST(FileWatcher, RenamedAwayWatchedDirectoryIsRewatchedAfterInPlaceRecreation)
    {
        TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_RenameSubDirectory");
        const std::filesystem::path     subPath = temporaryDirectory.path() / "sub";
        std::error_code                 error;
        std::filesystem::create_directories(subPath, error);
        ASSERT_FALSE(error) << "建子目录失败：" << error.message();

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string(), true));
        ASSERT_TRUE(watcher->start());

        // 武装没有公开读数：先写子目录里的对照文件并等它被报出，再改名
        ASSERT_TRUE(writeUntilObserved(
                [&](int round)
                {
                    std::ofstream armingFile(subPath / "arming.yaml");
                    armingFile << "arming: " << round;
                },
                [&recorder] { return recorder.sawFileNamed("arming.yaml"); }, std::chrono::seconds(3)))
                << "递归监视没有武装起来";

        // 把子目录改名走开，再在原位置建一个同名新目录：之后不重新 addWatch，只看框架自己收尾
        const std::filesystem::path movedPath = temporaryDirectory.path() / "sub.moved";
        std::filesystem::rename(subPath, movedPath, error);
        ASSERT_FALSE(static_cast<bool>(error)) << "改名走开失败：" << error.message();
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        ASSERT_TRUE(std::filesystem::create_directories(subPath));

        // 跨过至少一个自愈节拍：补挂新目录要么由同批通知里的 Created 完成，要么靠这份复查
        std::this_thread::sleep_for(std::chrono::milliseconds(1600));

        {
            std::ofstream probeFile(subPath / "after_rename.yaml");
            probeFile << "back: true";
        }

        const bool receivedEvent = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("after_rename.yaml"); }, 3000);

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "被改名走开的子目录占住了监视键，原地重建的同名目录从此收不到事件";
    }

    /**
     * @brief 钉住（Windows）：只要一层的目录被改名之后，监视范围不能自己长成递归
     * @details 被监视目录是另一个被监视目录的子项时，改名由父目录报出，实现会把条目搬到新键。
     *          搬的时候若无条件登记进递归覆盖集，新位置下后来新建的子目录就会被自动补挂，
     *          调用方只要一层的请求被悄悄扩成整棵树。判据是「深层文件不出现」，
     *          同时用「子目录本身出现了」证明监视确实跟到了新位置，避免把「监视死了」测成通过。
     */
    TEST(FileWatcher, RenamedNonRecursiveWatchDoesNotGrowIntoRecursiveCoverage)
    {
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_RenameLevel");
        const std::filesystem::path           parentDirectory = temporaryDirectory.path() / "parent";
        const std::filesystem::path           childDirectory  = parentDirectory / "plain";
        ASSERT_TRUE(std::filesystem::create_directories(childDirectory));

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(parentDirectory.string(), false));
        ASSERT_TRUE(watcher->addWatch(childDirectory.string(), false));
        ASSERT_TRUE(watcher->start());

        // 武装没有公开读数：写子目录里的对照文件并等它被报出，再改名
        ASSERT_TRUE(writeUntilObserved(
                [&](int round)
                {
                    std::ofstream armingFile(childDirectory / "arming.yaml");
                    armingFile << "arming: " << round;
                },
                [&recorder] { return recorder.sawFileNamed("arming.yaml"); }, std::chrono::seconds(3)))
                << "子目录监视没有武装起来";

        const std::filesystem::path movedDirectory = parentDirectory / "plain.moved";
        std::error_code             renameError;
        std::filesystem::rename(childDirectory, movedDirectory, renameError);
        ASSERT_FALSE(static_cast<bool>(renameError)) << "改名失败：" << renameError.message();
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        const std::filesystem::path nestedDirectory = movedDirectory / "nested";
        ASSERT_TRUE(std::filesystem::create_directories(nestedDirectory));
        const bool sawNested = TestSupport::waitForCondition([&recorder]() { return recorder.sawFileNamed("nested"); }, 3000);
        ASSERT_TRUE(sawNested) << "改名后的监视没跟过去，下面的「深层没事件」就是假绿";

        // 控制写：改名后的条目必须按新路径派发，否则下面的「深层没事件」可能只是路径前缀还停在旧键
        ASSERT_TRUE(temporaryDirectory.writeNestedFile("parent/plain.moved/marker.yaml", "moved: true\n"));
        const bool sawMarkerFromMovedPath = TestSupport::waitForCondition([&recorder]() { return recorder.sawPathEndingWith("plain.moved\\marker.yaml"); }, 3000);
        ASSERT_TRUE(sawMarkerFromMovedPath) << "改名后派发的路径前缀仍是旧键：条目没有被搬到新位置";

        ASSERT_TRUE(temporaryDirectory.writeNestedFile("parent/plain.moved/nested/deep.yaml", "leaked: true\n"));
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));

        watcher->stop();
        EXPECT_FALSE(recorder.sawFileNamed("deep.yaml")) << "只要一层的监视在改名后被扩成了递归监视";
    }

    /**
     * @brief 钉住（Windows）：监视目录数超过单次等待上限时，尾部目录也要收得到事件
     * @details WaitForMultipleObjects 单次最多等 64 个对象（含停止事件，因此目录只有 63 个额度）。
     *          原实现只截前 63 个、且遍历顺序稳定，排在后面的目录永远进不了等待集——它们的事件
     *          永久丢失。这里递归监视 70 个子目录，写最后一个子目录里的文件来钉住轮转切片
     */
    TEST(FileWatcher, WatchesMoreDirectoriesThanOneWaitBatch)
    {
        constexpr int                   kSubDirectoryCount = 70; // 超过 63 才会触发截断
        TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_ManyDirectories");
        std::error_code                 error;
        for (int index = 0; index < kSubDirectoryCount; ++index)
        {
            std::filesystem::create_directories(temporaryDirectory.path() / ("sub-" + std::to_string(index)), error);
            ASSERT_FALSE(error) << "建子目录失败：" << error.message();
        }

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string(), true));
        ASSERT_TRUE(watcher->start());

        // 写在最靠后的子目录里：只截前 63 个的实现恰好把它排在等待集之外。
        // 递归武装没有公开读数，改内容重写到 tail.yaml 被报出为止
        const bool receivedEvent = writeUntilObserved(
                [&](int round)
                {
                    std::ofstream tailFile(temporaryDirectory.path() / ("sub-" + std::to_string(kSubDirectoryCount - 1)) / "tail.yaml");
                    tailFile << "tail: " << round << "\n";
                },
                [&recorder] { return recorder.sawFileNamed("tail.yaml"); }, std::chrono::seconds(5));

        watcher->stop();
        EXPECT_TRUE(receivedEvent) << "排在等待批次之外的目录收不到事件：批次没有轮转";
    }
#endif

    /**
     * @brief 钉住：并发涌入同一个被监视目录的通知不允许静默丢失
     * @details 8 线程共写 1200 个文件，契约是「要么每个文件都收到事件，要么收到一条 NeedsRescan
     *          让消费方去重扫」。两头都不占就是丢事件，而 Windows 在这种丢法上给的是「成功、零字节」
     *          的完成而不是 ERROR_NOTIFY_ENUM_DIR（探针读数见 Win32FileWatcher::processEntry）。
     *          期望集合只收「确实写成功」的文件名，灌入失败不算丢失。
     * @note 断言取两支之或，不赌调度时序：慢机器上排得过来就走「收齐」那一支，同样算通过。
     *       判定侧只查表、不重建索引：轮询若把记录器的锁占满，监听线程就卡在回调里不再排空通知
     *       缓冲，这条用例测的就不再是平台而是自己有多慢。
     */
    TEST(FileWatcher, ConcurrentChangesAreNeverSilentlyDropped)
    {
        constexpr std::size_t                 kFloodFileCount   = 1200;
        constexpr std::size_t                 kFloodThreadCount = 8;
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Overflow");

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        ASSERT_TRUE(watcher->start());
        // 武装没有公开读数：先写到对照文件被报出，再开始灌入
        ASSERT_TRUE(writeUntilObserved([&](int round) { ASSERT_TRUE(temporaryDirectory.writeFile("arming.yaml", "arming: " + std::to_string(round) + "\n")); },
                                       [&recorder] { return recorder.sawFileNamed("arming.yaml"); }, std::chrono::seconds(3)))
                << "监视没有武装起来";

        const std::vector<std::string> writtenNames = floodDirectory(temporaryDirectory, kFloodFileCount, kFloodThreadCount);
        ASSERT_GT(writtenNames.size(), kFloodFileCount * 3 / 4) << "灌入本身就失败了大半，这条用例没法判断事件有没有丢";

        const bool everythingArrived = TestSupport::waitForCondition(
                [&recorder, &writtenNames]()
                {
                    // 两支任一到位即算判定完成：收齐了（没溢出），或漏了但拿到重扫信号
                    return recorder.sawRescan() || recorder.missingFileCount(writtenNames) == 0;
                },
                8000);
        const std::size_t missingCount = recorder.missingFileCount(writtenNames);

        watcher->stop();
        EXPECT_TRUE(everythingArrived || recorder.sawRescan()) << "丢了 " << missingCount << " 个文件的事件，又没有派发任何「该重扫」信号——事件被静默丢弃";
    }

    /**
     * @brief 钉住：消费方停摆把内核那份内部队列顶爆时，必须拿到「该重扫」而不是什么都没有
     * @details Windows 在这种丢法上给两种告状：`ERROR_NOTIFY_ENUM_DIR` 与「成功、零字节」的完成，
     *          而实测常见的是后者（裸 API 探针：消费侧每批停 50 ms、并发写 1200 个文件，零字节完成
     *          出现 3 次、`ERROR_NOTIFY_ENUM_DIR` 一次没报，上千个文件名再也不出现）。两条出口都要
     *          落到 NeedsRescan，否则「要么收齐、要么告状」的契约两头都不成立。
     *          停摆的时长取「灌完那 2000 个文件为止」：溢出要的是停摆期间堆够一个读缓冲，写成固定
     *          毫秒数就是在赌生产比消费快，CI 的负载会把这种赌注变成红（实测见过一次）。
     * @note 严格那一支只在 Windows 断言：inotify 的队列上限以万条计，同样的停摆丢不出溢出，
     *       Linux 侧走「收齐」那一支。
     */
    TEST(FileWatcher, StalledConsumerIsToldToRescanInsteadOfLosingEvents)
    {
        constexpr std::size_t                 kFloodFileCount   = 2000;
        constexpr std::size_t                 kFloodThreadCount = 8;
        const TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_StalledConsumer");

        const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
        ASSERT_NE(watcher, nullptr);

        FileWatchRecorder recorder;
        std::atomic_flag  hasStalled = ATOMIC_FLAG_INIT;
        std::atomic<bool> isFloodFinished{false};
        watcher->setDebounceInterval(std::chrono::milliseconds(0));
        watcher->setCallback(
                [&recorder, &hasStalled, &isFloodFinished](const std::string_view filePath, const FileChangeType changeType)
                {
                    recorder.record(filePath, changeType);
                    // 只停这一次，且停在第一批刚被取走的时候。停到「灌完」为止而不是赌一个固定毫秒数：
                    // 挂着的读要被灌满才谈得上溢出，而写线程在满载 runner 上能多慢是没准的——实测 CI 上
                    // 停 200 毫秒一条都没丢，于是下面那两条「必须溢出」的判据双双落空（用例红，红的还是
                    // 构造而不是实现）。等到灌完，这个溢出条件就是造出来的，不是等出来的
                    if (!hasStalled.test_and_set())
                    {
                        const auto stallDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
                        while (!isFloodFinished.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < stallDeadline)
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds{2});
                        }
                    }
                });

        ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
        ASSERT_TRUE(watcher->start());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        const std::vector<std::string> writtenNames = floodDirectory(temporaryDirectory, kFloodFileCount, kFloodThreadCount);
        isFloodFinished.store(true, std::memory_order_release);
        ASSERT_GT(writtenNames.size(), kFloodFileCount * 3 / 4) << "灌入本身就失败了大半，这条用例没法判断事件有没有丢";

        const bool everythingArrived =
                TestSupport::waitForCondition([&recorder, &writtenNames]() { return recorder.sawRescan() || recorder.missingFileCount(writtenNames) == 0; }, 8000);
        const std::size_t missingCount = recorder.missingFileCount(writtenNames);
        const bool        rescanned    = recorder.sawRescan();

        watcher->stop();
        EXPECT_TRUE(everythingArrived || rescanned) << "丢了 " << missingCount << " 个文件的事件，又没有派发任何「该重扫」信号——事件被静默丢弃";
#ifdef _WIN32
        // 停摆覆盖整个灌入过程，因此这一档必然丢出溢出（探针读数见 @details），Windows 侧再钉两条：
        // 一条没丢就是构造失效（用例白跑而报告全绿）；丢了却没告状就是那条「成功、零字节」的溢出
        // 告状被当成没事发生
        EXPECT_GT(missingCount, 0U) << "消费方停摆 200 ms 也一条都没丢掉：这个构造已不触溢出路径，用例需要加强";
        EXPECT_TRUE(rescanned) << "丢了 " << missingCount << " 个文件的事件却没告状：零字节完成被当成「没事发生」";
#endif
    }

    TEST(FileWatcher, DestructorStopsRunningWatcherSafely)
    {
        TestSupport::TemporaryDirectory temporaryDirectory("FileWatcher_Destructor");
        {
            // recorder 必须先于 watcher 声明：作用域退出时按声明逆序销毁，watcher 先析构
            // （停线程并等它退出），回调不可能再触碰 recorder；反过来写则是 recorder 先
            // 销毁，watcher 线程的最后一次回调会写进已析构的对象（LeakSanitizer 报泄漏）
            FileWatchRecorder recorder;

            const std::unique_ptr<FileWatcher> watcher = FileWatcher::create();
            ASSERT_NE(watcher, nullptr);
            watcher->setCallback([&recorder](const std::string_view filePath, const FileChangeType changeType) { recorder.record(filePath, changeType); });

            ASSERT_TRUE(watcher->addWatch(temporaryDirectory.path().string()));
            ASSERT_TRUE(watcher->start());
            ASSERT_TRUE(temporaryDirectory.writeFile("before-destroy.yaml", "x: 1\n"));
            // 故意不调用 stop()，析构必须自行停线程且不崩溃
        }
        SUCCEED();
    }

    /**
     * @brief 只暴露防抖判定的探针监听器：不碰真实句柄，单独量防抖表这套记账
     * @details 防抖表（哪条路径在窗口内已被派发过）住在基类的派发路径上，而真实监听器要靠内核
     *          事件才走到那里。本类把基类的登记与线程那一层全部空实现，只把 shouldDispatchChange
     *          开成 touch()，于是用例可以按「监听线程的节奏」逐条问要不要派发，不受文件系统时序
     *          与平台差异影响。代价是它不能用来验证真实监听行为——那些用例另用真监听器。
     */
    class DebounceProbeWatcher : public FileWatcher
    {
    public:
        /**
         * @brief 以监听线程的身份问一次「这条路径要不要派发」
         * @param filePath 发生变更的文件路径
         * @return true 需要派发
         */
        bool touch(const std::string &filePath)
        {
            return shouldDispatchChange(filePath);
        }

        /**
         * @brief 空实现：探针不登记任何路径，恒报成功
         * @details 基类在这里向平台登记路径；探针直接返回 true，让调用点以为登记成功，从而只走
         *          shouldDispatchChange 那条判定，不产生文件系统副作用。
         * @return 恒为 true
         */
        bool addWatch(const std::string_view, const bool) override
        {
            return true;
        }
        /**
         * @brief 空实现：探针没有登记过路径，注销恒报成功
         * @details 与基类的差别只在「什么都不做」：没有内核登记要撤，恒返回 true 让注销调用点
         *          拿到成功，用例不必为探针造登记。
         * @return 恒为 true
         */
        bool removeWatch(const std::string_view) override
        {
            return true;
        }
        /**
         * @brief 丢弃回调：探针不派发，判定结果由用例直接调 touch() 取
         * @details 基类保存回调并在真实变更时调用；探针恒不触发派发，存下来也永远不会被调用，
         *          因此不留成员、不入表，避免让人误以为它会回话。
         */
        void setCallback(FileChangeCallback) override
        {
        }
        /**
         * @brief 空实现：探针不起监听线程，恒报启动成功
         * @details 基类在这里建线程、等平台句柄就绪；探针没有线程可起，返回 true 只为让「启动
         *          失败就中止用例」的调用点继续往下走。
         * @return 恒为 true
         */
        bool start() override
        {
            return true;
        }
        /**
         * @brief 空实现：探针没有线程要收口
         * @details 基类要等监听线程退出并回收平台句柄；探针从未起线程，这里只保留基类接口的语义
         *          位置，重复调用也无副作用。
         */
        void stop() override
        {
        }
        /**
         * @brief 恒报未运行：探针从不启动监听
         * @details 基类问的是监听线程是否活着；探针没有线程，恒为 false。不能改成 true——那会让
         *          用例以为有线程在跑，进而等一次永远不会发生的派发。
         * @return 恒为 false
         */
        [[nodiscard]] bool isRunning() const noexcept override
        {
            return false;
        }
    };

    /**
     * @brief 钉住：涌入的路径数超过防抖表上限时，已记账的抑制仍然有效，只有挤不进表的路径不抑制
     * @details 上限的实现换过两版，两版都有代价：「每次插入都重扫整表」把单次判定从 934 ns 顶到
     *          8115 ns（6000 条路径实测），监听线程一停摆就是通知缓冲被憋爆；「满表即整表清空」更糟，
     *          把刚派发过、还在窗口里的路径全放回去重复派发。现在按「最近触发」淘汰，且表满到连表尾
     *          都在窗口内时不再挤占。
     */
    TEST(FileWatcher, SuppressionsSurviveAPathFloodBeyondTheTableCap)
    {
        constexpr std::size_t kFloodPathCount = 5000;
        DebounceProbeWatcher  watcher;
        watcher.setDebounceInterval(std::chrono::milliseconds(5000));

        // 表还没满之前记下的路径，要能在整轮涌入之后仍处于被抑制状态
        const std::string earlyPath = "config-early.yaml";
        EXPECT_TRUE(watcher.touch(earlyPath)) << "第一次见到这条路径本就该派发";
        EXPECT_FALSE(watcher.touch(earlyPath)) << "窗口内的重复事件应当被抑制";

        for (std::size_t index = 0; index < kFloodPathCount; ++index)
        {
            static_cast<void>(watcher.touch("flood-" + std::to_string(index) + ".yaml"));
        }

        EXPECT_FALSE(watcher.touch(earlyPath)) << "防抖表被涌入的路径撑满后，把已在窗口内的记录整表清空了：这条路径会被重复派发";

        // 表满且最旧一条都还在窗口内时，新路径不记账：本窗口内它每次都派发（这是有意的取舍，
        // 挤占只会让被挤掉的那条立刻当「新路径」插回来，来回抖动）
        const std::string untrackedPath = "config-untracked.yaml";
        EXPECT_TRUE(watcher.touch(untrackedPath)) << "挤不进防抖表的路径按「未记账」处理，照常派发";
        EXPECT_TRUE(watcher.touch(untrackedPath)) << "同一条未记账的路径不该被窗口抑制";
    }

} // namespace AsynGyanis::Platform
