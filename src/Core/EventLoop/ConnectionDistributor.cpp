#include "Core/EventLoop/ConnectionDistributor.h"

#include "Base/Exception/InvalidArgumentException.h"
#include "Base/Log/LogMacros.h"
#include "Platform/IO/FileDescriptor.h"

#include <memory>
#include <utility>

namespace AsynGyanis::Core
{
    namespace
    {
        /**
         * @brief 描述符的交接句柄：没人接手就关闭
         * @details 投递出去的回调可能永远不执行（目标循环先退出，队列里的内容被丢弃），
         *          此时描述符必须有人归还，否则每丢一条连接就漏一个描述符。把描述符包进这个
         *          对象、与回调一起被捕获，回调没跑就由它析构时关闭；接手方 take() 之后
         *          所有权归对方，本对象析构不再重复关闭。
         */
        class HandoffDescriptor
        {
        public:
            /**
             * @brief 接管一个待交接的描述符
             * @details 构造即接管所有权：此后本对象析构会关闭它，除非 take() 先把所有权交出去。类不可拷贝，
             *          因此不会出现两个对象关同一个描述符。
             * @param fileDescriptor 待交接的描述符；kInvalid 也允许，用于「本次没有描述符要交」的路径
             */
            explicit HandoffDescriptor(const int fileDescriptor) noexcept : m_fileDescriptor(fileDescriptor)
            {
            }

            /**
             * @brief 没人接手时归还描述符
             * @details 回调被丢弃（目标循环先退出，队列内容整个扔掉）时不会走到 take()，关闭就落在这里；
             *          已被 take() 取走的对象成员已复位成 kInvalid，析构因此不再做任何事，也不会重复关闭。
             */
            ~HandoffDescriptor()
            {
                if (Platform::FileDescriptor::isValid(m_fileDescriptor))
                {
                    Platform::FileDescriptor::close(m_fileDescriptor);
                }
            }

            HandoffDescriptor(const HandoffDescriptor &) = delete;

            HandoffDescriptor &operator=(const HandoffDescriptor &) = delete;

            /**
             * @brief 取走描述符并放弃所有权
             * @return int 描述符；本对象此后不再关闭它
             */
            [[nodiscard]] int take() noexcept
            {
                const int fileDescriptor = m_fileDescriptor;
                m_fileDescriptor         = Platform::FileDescriptor::kInvalid;
                return fileDescriptor;
            }

        private:
            int m_fileDescriptor{Platform::FileDescriptor::kInvalid}; ///< 待交接的描述符
        };
    } // namespace

    void ConnectionDistributor::addWorker(EventLoop &loop, Adopter adopter)
    {
        // 空接手动作当场拒绝。悄悄不登记会留下一个「工作循环比配得少」的部署：
        // 连接集中投到剩下的循环上，而日志里一个字都没有——与「配置键没被读到」同一类静默变形。
        // 真把空对象投出去则是在目标线程上抛 bad_function_call，更难查，故在这里就拒；
        // 用法错误按框架口径走 logic_error 分支，调用方能与运行期故障分开捕获
        if (!adopter)
        {
            throw Base::InvalidArgumentException("给连接分发器登记工作循环时接手动作为空："
                                                 "请传入一个以连接描述符为参数的可调用体；"
                                                 "不希望某个循环参与分发就不要登记它");
        }
        m_workers.push_back(Worker{&loop, std::move(adopter)});
    }

    std::size_t ConnectionDistributor::workerCount() const noexcept
    {
        return m_workers.size();
    }

    bool ConnectionDistributor::distribute(const int fileDescriptor) noexcept
    {
        if (m_workers.empty() || !Platform::FileDescriptor::isValid(fileDescriptor))
        {
            return false;
        }

        // 登记顺序即轮转顺序：取一个名额再推进，两条线程同时进来也只是各占一格，不会都拿到同一个下标
        const std::size_t index  = m_nextWorkerIndex.fetch_add(1, std::memory_order_relaxed) % m_workers.size();
        Worker           &worker = m_workers[index];

        // 交接句柄与回调一起投递：目标循环先退出时回调被丢弃，句柄析构把描述符关上。
        // 本函数是 noexcept 而这两步都会分配，因此不能任由分配失败升级成 terminate：
        // - 句柄还没建起来：按「没人接手」返回 false，描述符仍归调用方（由它关闭）；
        // - 句柄一旦建成，所有权就算交出去了——此后一律返回 true，免得调用方再关一次同一个
        //   号（那个号可能已被复用），未执行的投递由句柄自己把它关掉
        std::shared_ptr<HandoffDescriptor> handoff;
        try
        {
            handoff = std::make_shared<HandoffDescriptor>(fileDescriptor);
        } catch (...)
        {
            return false;
        }

        try
        {
            worker.loop->scheduler().postRemote(
                    [adopter = worker.adopter, handoff]() mutable
                    {
                        // take() 之后这个号就没有主人了：adopter 抛出（构造会话失败、bad_alloc）时
                        // 必须就地关掉，否则每失败一次就漏一条描述符——投递「没被执行」由句柄析构
                        // 兜住，而「执行了但抛了」没有任何人会关它
                        const int descriptor = handoff->take();
                        try
                        {
                            adopter(descriptor);
                        } catch (...)
                        {
                            Platform::FileDescriptor::close(descriptor);
                            throw;
                        }
                    });
        } catch (...)
        {
            // 投递排不上队：回调没进队列，句柄随本函数返回析构并关上这条描述符。
            // 返回值仍是 true——所有权已经在句柄手上，调用方再关一次可能关到被复用的号。
            // 但派发成功计数不涨：这条连接没有派给任何工作循环，把它算进「派发成功」会让
            // 该指标在过载时虚高，而过载恰恰是没人会去核对绝对值的时候
            LOG_WARN_FMT("ConnectionDistributor: 连接未能交给工作循环（投递无法排队），该连接已关闭");
            return true;
        }

        m_distributedCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    std::size_t ConnectionDistributor::distributedCount() const noexcept
    {
        return m_distributedCount.load(std::memory_order_relaxed);
    }
} // namespace AsynGyanis::Core
