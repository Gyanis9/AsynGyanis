// TestQuicConnectionCore.cpp —— QUIC 连接状态机用例
//
// 这块不需要 socket、不需要事件循环、也不需要真实网络：测试里带一个「最小客户端」
// （`InMemoryQuicClient`），它只做组包与解包，跨包状态自己记，把 `QuicConnectionCore` 当对端来打。
// 于是整条链（组包器 + 报文头/帧编解码 + 包保护 + TLS 胶水 + 状态机）在一次单测里跑完，断言全落在字节上。
//
// 覆盖：
//   1) 端到端握手到 Established，且对端传输参数被解出并过了 §7.3 的连接标识绑定校验；
//   2) 确认帧：服务端收到触发确认的包后要回 ACK，确认的就是那些包号，延迟字段按本端指数换算；
//   3) 该丢的丢：目的标识不合、垃圾字节、空数据报，都不报错也不产出；
//   4) 乱序 CRYPTO 分片先缓存、凑齐再按序喂 TLS（§19.6 + §7.5）——只喂后半段时服务端必须没反应；
//   5) 对端参数里的 initial_source_connection_id 与实际收到的不符 → 发 CONNECTION_CLOSE 收口；
//   6) HANDSHAKE_DONE 只在「握手完成 + 对端确认过 Handshake 空间的包」之后发，只出现在 1-RTT 包里，
//      没被确认之前随探针重发、确认之后不再发（§19.20 与 §19 表 3 的 Protection 列）；
//   7) 恢复层接进来之后的四条补发路：探测超时补在途字节、时间阈值判丢后补发、重复 ACK 也要判丢补发、
//      没字节可补时退化成一个 PING；以及在途清空后定时器跟着撤掉（RFC 9002 §6.1.2、§6.2、§A.7）；
//   8) 出流量的两道闸：与已交字节重叠的 CRYPTO 分片剪掉再交给 TLS（§7.5），以及地址验证之前回量
//      夹在三倍已收字节以内、连重发与探针也不例外（RFC 9000 §8.1）；
//   9) 解到对端的 Handshake 报文后 Initial 空间整体退休：不再补发它的字节，也不再为它亮定时器
//      （RFC 9001 §4.9.1 + RFC 9002 §A.11）；
//  10) 空闲超时：有效值取两端宣告里较小的那一个，到点静默关闭（不收口、不留待发），且探测期间
//      把自己撑住不关（RFC 9000 §10.1）；
//  11) 乱序与重叠的 CRYPTO 分片按覆盖区合并，跨界重传也能把握手接上（§19.8）；
//  12) 流与流量控制：1-RTT 包里带 STREAM 数据出去、对端的 STREAM 帧按序交付并在使用后补窗口、
//      带数据的包判丢后按原偏移重发、越界与「流帧出现在 Initial 包里」各按错误码收口；正文比额度大
//      时先停在窗口上，对端回了窗口之后再一字节不少地按序发完（RFC 9000 §4、§19.4–§19.11）。
//  13) 1-RTT 密钥更新：对端翻相位就把下一代读密钥提成当前并跟着翻写密钥；本端要自己发起得先等到
//      本相位有包被确认；相位对不上的包直接丢（RFC 9001 §6）。
// 证书用仓库内的自签夹具（与 HTTPS、TLS 胶水用例同一份），因此不依赖任何外部服务。

#include "Net/Quic/QuicConnectionCore.h"

#include "Net/Quic/Codec/QuicFrame.h"
#include "Net/Quic/Codec/QuicPacketHeader.h"
#include "Net/Quic/Codec/QuicTransportParameters.h"
#include "Net/Quic/Crypto/QuicHeaderProtection.h"
#include "Net/Quic/Crypto/QuicKeySchedule.h"
#include "Net/Quic/Crypto/QuicPacketKeys.h"
#include "Net/Quic/Crypto/QuicPacketProtection.h"
#include "Net/Quic/Crypto/QuicTlsContext.h"
#include "Net/Quic/QuicPacketBuilder.h"
#include "Net/Quic/Recovery/QuicCongestionControl.h"
#include "Net/Quic/Recovery/QuicCubicCongestion.h"
#include "NetTestSupport.h"
#include "Platform/IO/DatagramSocket.h"

#include "AllocationProbe.h"
#include "ExpectedAssertions.h"

#include <gtest/gtest.h>

#include <openssl/ssl.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        using AsynGyanis::Net::TestSupport::makeBytesFromHex;
        using Timestamp = QuicConnectionCore::Timestamp;

        using AsynGyanis::TestSupport::AllocationProfile;
        using AsynGyanis::TestSupport::kMeasurementIterations;
        using AsynGyanis::TestSupport::measurePerOperation;

        /// 客户端自报的源连接标识（也是它参数里 ISCID 该填的值）
        const std::vector<std::uint8_t> kClientConnectionId = makeBytesFromHex("0610c9aedfc9e2edb1");
        /// 客户端凭空造的目的标识：Initial 密钥由它推导，服务端参数里的 ODCID 也是它
        const std::vector<std::uint8_t> kOriginalDestinationConnectionId = makeBytesFromHex("2b7e1234fab5d789");
        /// 本测试里服务端签发的连接标识
        const std::vector<std::uint8_t> kServerConnectionId = makeBytesFromHex("f0eec687a7eb7f48c311");

        /// 一个明显不等于任何已签发标识的连接标识
        const std::vector<std::uint8_t> kUnknownConnectionId = makeBytesFromHex("1122334455667788");

        /// 16 字节的占位无状态重置令牌：对端给过来的令牌本端目前只存不核（§10.3 的接收侧还没做）
        const std::vector<std::uint8_t> kPlaceholderResetToken = makeBytesFromHex("000102030405060708090a0b0c0d0e0f");

        /**
         * @brief 测试夹具的 SSL 上下文持有者
         * @details 与 TLS 胶水用例同一套写法：服务端装仓库内的自签证书，客户端关掉校验才握得上手
         */
        class FixtureContext
        {
        public:
            FixtureContext()                                  = default;
            FixtureContext(const FixtureContext &)            = delete;
            FixtureContext &operator=(const FixtureContext &) = delete;
            /**
             * @brief 移交底层 OpenSSL 上下文的所有权
             * @details 移交后把源对象置空：两个对象都持同一指针时，先析构的那个会释放，
             *          后析构的再释放一次就是二次释放。
             * @param other 被移交的夹具上下文
             */
            FixtureContext(FixtureContext &&other) noexcept : m_context(other.m_context)
            {
                other.m_context = nullptr;
            }
            /**
             * @brief 释放底层 OpenSSL 上下文
             * @details 空指针是合法状态（证书加载失败的 server() 就交回一个空的），这里只判空、不报错。
             */
            ~FixtureContext()
            {
                if (m_context != nullptr)
                {
                    SSL_CTX_free(m_context);
                }
            }

            /// @return FixtureContext 客户端上下文
            [[nodiscard]] static FixtureContext client()
            {
                FixtureContext holder;
                holder.m_context = SSL_CTX_new(TLS_client_method());
                SSL_CTX_set_min_proto_version(holder.m_context, TLS1_3_VERSION);
                SSL_CTX_set_verify(holder.m_context, SSL_VERIFY_NONE, nullptr);
                return holder;
            }

            /**
             * @brief 造一份服务端上下文
             * @param certificateFileName 夹具目录下的证书文件名；要把握手航班撑长时换带填充链的 test_chain_cert.pem
             * @return FixtureContext 服务端上下文；证书加载失败交出空指针，由用例断言
             */
            [[nodiscard]] static FixtureContext server(const std::string_view certificateFileName = "test_cert.pem")
            {
                FixtureContext holder;
                holder.m_context = SSL_CTX_new(TLS_server_method());
                SSL_CTX_set_min_proto_version(holder.m_context, TLS1_3_VERSION);
                const std::string certificatePath = (std::filesystem::path(TEST_FIXTURES_DIR) / certificateFileName).string();
                const std::string keyPath         = (std::filesystem::path(TEST_FIXTURES_DIR) / "test_key.pem").string();
                if (SSL_CTX_use_certificate_chain_file(holder.m_context, certificatePath.c_str()) != 1 ||
                    SSL_CTX_use_PrivateKey_file(holder.m_context, keyPath.c_str(), SSL_FILETYPE_PEM) != 1)
                {
                    SSL_CTX_free(holder.m_context);
                    holder.m_context = nullptr;
                }
                return holder;
            }

            /**
             * @brief 取底层 OpenSSL 上下文
             * @details 裸指针只借不转交：所有权仍归夹具，调用方不得自己释放。
             * @return SSL_CTX * 上下文指针，加载失败时为空
             */
            [[nodiscard]] SSL_CTX *get() const noexcept
            {
                return m_context;
            }

        private:
            SSL_CTX *m_context{nullptr}; ///< 底层 OpenSSL 上下文
        };

        /// @return std::span<const std::uint8_t> 把字符串按二进制字节看；空串给空视图而不是空指针
        std::span<const std::uint8_t> asBytes(const std::string &text)
        {
            return text.empty() ? std::span<const std::uint8_t>{} : std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
        }

        /**
         * @brief 客户端一侧的包号空间：包保护密钥、发包号，以及已收包号与握手字节的偏移
         * @details 这些字段被故意做成公开可写：用例要直接改密钥（造换代）、改抑制标志（造永久在途）、
         *          塞乱序段（造乱序到达）——站在封装的对面才有办法构造这些状态。
         */
        struct ClientSpace
        {
            std::optional<QuicPacketKeys>                      readKeys{};
            std::optional<QuicPacketKeys>                      writeKeys{};
            std::uint64_t                                      nextPacketNumber{0};
            std::optional<std::uint64_t>                       largestReceived{};                 ///< 已解密通过的最大包号，还原截断包号要靠它
            std::set<std::uint64_t>                            receivedPacketNumbers{};           ///< 已解密通过的包号，回 ACK 的原料
            std::size_t                                        receivedCryptoByteCount{0};        ///< 已交给 TLS 的握手字节数，也就是下一个期望偏移
            std::map<std::uint64_t, std::vector<std::uint8_t>> laterCryptoFragments{};            ///< 早到的乱序段，按偏移存
            bool                                               isAcknowledgementPending{false};   ///< 收过触发确认的包还没回 ACK
            bool                                               suppressesAcknowledgements{false}; ///< 本空间从此不再回 ACK，用来制造永久在途
            std::optional<QuicPacketKeys>                      nextReadKeys{};                    ///< 服务端更新之后本端要用的读密钥（RFC 9001 §6.3）
            std::optional<QuicPacketKeys>                      previousReadKeys{};                ///< 本端换代之前的读密钥，晚到的旧包还要解（§6.5）
            std::optional<QuicPacketKeys>                      nextWriteKeys{};                   ///< 本端发起更新时要改用的写密钥
            bool                                               isSendKeyPhaseSet{false};          ///< 本端出 1-RTT 包时带的相位位
            bool                                               isReadKeyPhaseSet{false};          ///< 本端当前读密钥属于哪个相位，与发的是两套账（§6.5）
            std::array<std::uint64_t, 3>                       receivedEcnCounts{};               ///< 本空间收到的 ECT(0)、ECT(1)、CE 各几条，回 ACK 时原样报（§19.3.2）
            bool                                               isEcnFieldReadable{false};         ///< 本端是否读到过 ECN 字段；读不到就不报计数（§13.4.1 允许）
        };

        /// @return std::optional<QuicEncryptionLevel> 报文头对应的加密级别；本端不收的形态返回空
        std::optional<QuicEncryptionLevel> levelOf(const QuicPacketHeader &header)
        {
            if (!header.isLongHeader)
            {
                return QuicEncryptionLevel::Application;
            }
            switch (header.longPacketType)
            {
                case QuicLongPacketType::Initial:
                case QuicLongPacketType::ZeroRtt:
                    return QuicEncryptionLevel::Initial;
                case QuicLongPacketType::Handshake:
                    return QuicEncryptionLevel::Handshake;
                case QuicLongPacketType::Retry:
                    return std::nullopt;
            }
            return std::nullopt;
        }

        /**
         * @brief 测试用的最小客户端
         * @details 够把一次 TLS 1.3 握手跑完，并且像真实对端那样按级别收字节、回 ACK：它同时充当观测
         *          探头——解出来的帧在这里记账，用例直接读计数，不在用例里再解一遍包。
         *          不做乱序缓存，也不发流相关帧，那是上层替身的事。
         */
        class InMemoryQuicClient
        {
        public:
            /**
             * @brief 建客户端
             * @param context 客户端 SSL 上下文
             * @param sourceConnectionId 本端在第一个 Initial 里的源标识
             * @param mismatchedSourceConnectionId 要不要把参数里的 ISCID 写成别的值，用于 §7.3 绑定用例
             * @param maximumIdleTimeoutMilliseconds 本端宣告的 max_idle_timeout，0 表示不宣告（§18.2）
             * @param advertisedStreamWindowByteCount 本端在自己发起的那条双向流上宣告的流级额度，默认
             *        给够；用例要验「正文比额度大」时把它调小，好让流量控制而不是拥塞窗口先卡住
             */
            InMemoryQuicClient(SSL_CTX &context, std::vector<std::uint8_t> sourceConnectionId, const bool mismatchedSourceConnectionId = false,
                               const std::uint64_t maximumIdleTimeoutMilliseconds = 0, const std::uint64_t advertisedStreamWindowByteCount = 65536) :
                m_sourceConnectionId(std::move(sourceConnectionId))
            {
                ClientSpace &initial = spaceOf(QuicEncryptionLevel::Initial);
                initial.readKeys     = deriveQuicInitialPacketKeys(kOriginalDestinationConnectionId, QuicPacketDirection::ServerToClient);
                initial.writeKeys    = deriveQuicInitialPacketKeys(kOriginalDestinationConnectionId, QuicPacketDirection::ClientToServer);

                QuicTransportParameters parameters;
                parameters.initialMaximumData = 65536;
                // 三档流级额度默认都给够。§18.2 的视角是「各自发起」：0x05 管本端（客户端）发起的 0x00，
                // 0x06 管服务端发起的 0x01——所以服务端往 0x00 上写数据时受的是这一档的 bidi_local 管
                parameters.initialMaximumStreamDataBidirectionalLocal  = advertisedStreamWindowByteCount;
                parameters.initialMaximumStreamDataBidirectionalRemote = 65536;
                parameters.initialMaximumStreamDataUnidirectional      = 65536;
                parameters.initialMaximumBidirectionalStreams          = 128;
                parameters.initialMaximumUnidirectionalStreams         = 16;
                parameters.maximumIdleTimeoutMilliseconds              = maximumIdleTimeoutMilliseconds;
                parameters.initialSourceConnectionId                   = mismatchedSourceConnectionId ? kUnknownConnectionId : m_sourceConnectionId;
                std::string encoded;
                appendQuicTransportParameters(encoded, parameters);
                m_tls = std::make_unique<QuicTlsContext>(context, false, asBytes(encoded));
            }

            /// 把 TLS 交出的 Handshake 与 Application 级密钥补进本端对应空间（读密钥即服务端的写密钥）
            void adoptKeys()
            {
                for (const QuicEncryptionLevel level: {QuicEncryptionLevel::Handshake, QuicEncryptionLevel::Application})
                {
                    ClientSpace &space = spaceOf(level);
                    if (const QuicPacketKeys *reading = m_tls->keys(level, QuicKeyDirection::Reading); reading != nullptr && !space.readKeys.has_value())
                    {
                        space.readKeys = *reading;
                    }
                    if (const QuicPacketKeys *writing = m_tls->keys(level, QuicKeyDirection::Writing); writing != nullptr && !space.writeKeys.has_value())
                    {
                        space.writeKeys = *writing;
                        if (level == QuicEncryptionLevel::Application && space.readKeys.has_value())
                        {
                            // 本端既可能要发起更新，也要能回应更新：两代密钥先备好，替身才像真对端
                            space.nextWriteKeys = deriveQuicUpdatedPacketKeys(*writing);
                            space.nextReadKeys  = deriveQuicUpdatedPacketKeys(*space.readKeys);
                        }
                    }
                }
            }

            /**
             * @brief 本端发起一次 1-RTT 密钥更新：推进写密钥并翻发送侧的相位位
             * @details 读侧不动——对端还没跟上来，它的包仍用老一代密钥，本端的读密钥要等它换相位时才提升
             */
            void initiateKeyUpdate()
            {
                ClientSpace &space = spaceOf(QuicEncryptionLevel::Application);
                if (!space.nextWriteKeys.has_value())
                {
                    return;
                }
                space.writeKeys         = std::move(space.nextWriteKeys);
                space.nextWriteKeys     = deriveQuicUpdatedPacketKeys(*space.writeKeys);
                space.isSendKeyPhaseSet = !space.isSendKeyPhaseSet;
            }

            /**
             * @brief 手工发一条相位位翻过来、密钥却还是当前这一代的 PING
             * @details 「伪造密钥更新」的样子：本端解不开它，服务端也该同样解不开，用来验静默丢弃
             * @param level 用哪个级别发
             * @param packetNumberOverride 把包号压回这个值，用来模拟「比当前相位最老的包还老」的迟到包
             * @return std::vector<std::uint8_t> 一条数据报
             */
            [[nodiscard]] std::vector<std::uint8_t> buildPingWithFlippedKeyPhase(const QuicEncryptionLevel          level,
                                                                                 const std::optional<std::uint64_t> packetNumberOverride = std::nullopt)
            {
                std::string frames;
                appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
                ClientSpace        &space             = spaceOf(level);
                const bool          savedPhase        = space.isSendKeyPhaseSet;
                const std::uint64_t savedPacketNumber = space.nextPacketNumber;
                space.isSendKeyPhaseSet               = !savedPhase;
                if (packetNumberOverride.has_value())
                {
                    space.nextPacketNumber = *packetNumberOverride;
                }
                std::vector<std::uint8_t> datagram = buildDatagram(level, frames);
                space.isSendKeyPhaseSet            = savedPhase;
                space.nextPacketNumber             = savedPacketNumber;
                return datagram;
            }

            /// @return true 本端曾被迫提升读密钥代际，也就是服务端确实换过一次
            [[nodiscard]] bool sawServerKeyUpdate() const noexcept
            {
                return m_sawServerKeyUpdate;
            }

            /// @return 服务端最近一条 1-RTT 报文带的相位位
            [[nodiscard]] bool serverKeyPhase() const noexcept
            {
                return m_sawServerKeyPhase;
            }

            /**
             * @brief 之后发出的包都打这个目的标识，用来构造「路由不命中」的报文
             * @param destinationConnectionId 目的标识；交空即回到正常行为
             */
            void overrideDestinationConnectionId(std::vector<std::uint8_t> destinationConnectionId)
            {
                m_destinationOverride = std::move(destinationConnectionId);
            }

            /**
             * @brief 让本端在收到 Handshake 级报文时直接丢弃，模拟在途丢包
             * @param drop true 表示这些包一律不看
             */
            void dropHandshakePackets(const bool drop) noexcept
            {
                m_dropsAllHandshakePackets = drop;
            }

            /**
             * @brief 只跳过某个级别里一个包号的报文，用来造「中间空一包」的局面
             * @param level 要跳过的加密级别
             * @param packetNumber 要跳过的包号；交空回到正常行为
             */
            void skipPacketNumber(const QuicEncryptionLevel level, const std::optional<std::uint64_t> packetNumber) noexcept
            {
                m_skippedPacketLevel = level;
                m_skippedPacketNumbers.clear();
                if (packetNumber.has_value())
                {
                    m_skippedPacketNumbers.insert(*packetNumber);
                }
            }

            /**
             * @brief 跳过某个级别里的一批包号，用来造多个互不相邻的空洞
             * @param level 要跳过的加密级别
             * @param packetNumbers 要跳过的包号集合，替换掉之前的名单
             */
            void skipPacketNumbers(const QuicEncryptionLevel level, const std::initializer_list<std::uint64_t> packetNumbers) noexcept
            {
                m_skippedPacketLevel   = level;
                m_skippedPacketNumbers = packetNumbers;
            }

            /**
             * @brief 把某个级别的报文在本端一律当作「在路上丢了」，可撤销
             * @details 与 `suppressesAcknowledgements` 的分工要说清：那条是「收到了但扣着不 ACK」，
             *          那些包既升不了最大确认值也就永远判不成丢；本条是真的没收到，于是它们在下一次
             *          确认里成为「最大确认值之前的空洞」而被判丢。RFC 9002 §7.6 的持久拥塞要的正是
             *          这种成段黑洞，所以配套留一个放行的口子（`clearPacketBlackhole`）。
             * @param level 要黑洞化的级别
             */
            void blackholePackets(const QuicEncryptionLevel level) noexcept
            {
                m_blackholedLevel = level;
            }

            /// 撤销上面的黑洞：这个级别的新报文又能被收下、计入确认
            void clearPacketBlackhole() noexcept
            {
                m_blackholedLevel = std::nullopt;
            }

            /// 推进 TLS 并把产出的握手字节编成一批数据报
            [[nodiscard]] std::vector<std::vector<std::uint8_t>> buildFlight()
            {
                std::ignore = m_tls->drive();
                adoptKeys();
                std::vector<std::vector<std::uint8_t>> flight;
                while (const auto record = m_tls->takeOutboundRecord())
                {
                    if (record->level == QuicEncryptionLevel::Application)
                    {
                        continue; // 客户端在 1-RTT 没东西要发
                    }
                    ClientSpace &space = spaceOf(record->level);
                    if (!space.writeKeys.has_value())
                    {
                        continue;
                    }
                    QuicCryptoFrame crypto;
                    crypto.data = record->data;
                    std::string frames;
                    appendQuicFrame(frames, QuicFrame{crypto});
                    flight.push_back(buildDatagram(record->level, frames));
                }
                return flight;
            }

            /**
             * @brief 把第一条 Initial 里的握手字节按 [后半段, 前半段] 的顺序分成两个数据报
             * @details 用来验「乱序早到的 CRYPTO 必须先缓存」这条路：只发第一个返回值时 TLS 拿不到
             *          完整的 ClientHello，服务端不该有任何反应
             * @return 两个数据报：前一个是偏移靠后的分片，后一个是从头开始的分片
             */
            [[nodiscard]] std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>> buildReversedCryptoFragments()
            {
                const std::vector<std::uint8_t> handshakeBytes = takeHandshakeBytes();
                const std::size_t               splitPoint     = handshakeBytes.size() / 2;
                if (splitPoint == 0)
                {
                    // 客户端连一条握手字节都没产出，用例后续的断言自然会红，这里只保证不越界
                    return {};
                }

                std::vector<std::uint8_t> firstFragment(handshakeBytes.begin() + static_cast<std::ptrdiff_t>(splitPoint), handshakeBytes.end());
                std::vector<std::uint8_t> secondFragment(handshakeBytes.begin(), handshakeBytes.begin() + static_cast<std::ptrdiff_t>(splitPoint));
                return {makeCryptoDatagram(QuicEncryptionLevel::Initial, splitPoint, firstFragment), makeCryptoDatagram(QuicEncryptionLevel::Initial, 0, secondFragment)};
            }

            /**
             * @brief 把 ClientHello 分成 [0, 半) 与 [四分之一, 末尾) 两条重叠的数据报
             * @details 用来验「重传换了分片大小时要剪掉重叠的那一段」（§7.5）：不剪就会把重复字节
             *          喂给 TLS，握手当场报错收口
             * @return 两条数据报，前一条短、后一条从中间开始且盖住前一条的后半段
             */
            [[nodiscard]] std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>> buildOverlappingCryptoFragments()
            {
                const std::vector<std::uint8_t> handshakeBytes = takeHandshakeBytes();
                const std::size_t               halfPoint      = handshakeBytes.size() / 2;
                const std::size_t               quarterPoint   = handshakeBytes.size() / 4;
                if (halfPoint == 0 || quarterPoint == 0)
                {
                    return {};
                }
                const std::vector<std::uint8_t> head(handshakeBytes.begin(), handshakeBytes.begin() + static_cast<std::ptrdiff_t>(halfPoint));
                const std::vector<std::uint8_t> overlappingTail(handshakeBytes.begin() + static_cast<std::ptrdiff_t>(quarterPoint), handshakeBytes.end());
                return {makeCryptoDatagram(QuicEncryptionLevel::Initial, 0, head), makeCryptoDatagram(QuicEncryptionLevel::Initial, quarterPoint, overlappingTail)};
            }

            /**
             * @brief 把 ClientHello 分成 [后半段, 前 3/4 段] 两条跨界重叠的数据报
             * @details 用来验「重传换了分片大小」这一种合法写法：后一段的起点落在前一段之内，
             *          只按起点建索引的缓存会在喂完前 3/4 段之后再也找不到那个偏移，握手永远接不上
             * @return 两条数据报：先是偏移靠后的那一段，再是跨过它起点的那一段
             */
            [[nodiscard]] std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>> buildStraddlingCryptoFragments()
            {
                const std::vector<std::uint8_t> handshakeBytes  = takeHandshakeBytes();
                const std::size_t               halfPoint       = handshakeBytes.size() / 2;
                const std::size_t               straddlingPoint = handshakeBytes.size() * 3 / 4;
                if (halfPoint == 0 || straddlingPoint <= halfPoint)
                {
                    return {};
                }
                const std::vector<std::uint8_t> tail(handshakeBytes.begin() + static_cast<std::ptrdiff_t>(halfPoint), handshakeBytes.end());
                const std::vector<std::uint8_t> straddling(handshakeBytes.begin(), handshakeBytes.begin() + static_cast<std::ptrdiff_t>(straddlingPoint));
                return {makeCryptoDatagram(QuicEncryptionLevel::Initial, halfPoint, tail), makeCryptoDatagram(QuicEncryptionLevel::Initial, 0, straddling)};
            }

            /**
             * @brief 只发 ClientHello 的第一个字节：包合法、触发确认，但 TLS 拼不出任何消息
             * @return std::vector<std::uint8_t> 一条数据报，反放大额度的用例用它把服务端卡住
             */
            [[nodiscard]] std::vector<std::uint8_t> buildStubCryptoDatagram()
            {
                const std::vector<std::uint8_t> handshakeBytes = takeHandshakeBytes();
                if (handshakeBytes.empty())
                {
                    return {};
                }
                return makeCryptoDatagram(QuicEncryptionLevel::Initial, 0, {handshakeBytes.front()});
            }

            /**
             * @brief 为每个「收过触发确认的包、且已有写密钥」的空间各回一条只含 ACK 的包
             * @details 真实对端就是这么做的：服务端的发包记账、RTT 样本与 HANDSHAKE_DONE 都以它为依据。
             * @param leaveLargestUnacknowledged 这个级别不确认它收到的最新一包，用来制造「就差一包没被确认」
             * @return 至多三条数据报，按 Initial、Handshake、Application 的顺序
             */
            [[nodiscard]] std::vector<std::vector<std::uint8_t>> buildAcknowledgements(const std::optional<QuicEncryptionLevel> leaveLargestUnacknowledged = std::nullopt)
            {
                std::vector<std::vector<std::uint8_t>> acknowledgements;
                for (const QuicEncryptionLevel level: {QuicEncryptionLevel::Initial, QuicEncryptionLevel::Handshake, QuicEncryptionLevel::Application})
                {
                    ClientSpace &space = spaceOf(level);
                    if (space.suppressesAcknowledgements || !space.isAcknowledgementPending || !space.writeKeys.has_value() || !space.largestReceived.has_value())
                    {
                        continue;
                    }
                    std::set<std::uint64_t> acknowledged = space.receivedPacketNumbers;
                    std::uint64_t           largest      = *space.largestReceived;
                    if (level == leaveLargestUnacknowledged && acknowledged.size() > 1)
                    {
                        acknowledged.erase(std::prev(acknowledged.end()));
                        largest = *acknowledged.rbegin();
                    }
                    space.isAcknowledgementPending = false;
                    acknowledgements.push_back(makeAcknowledgementDatagram(level, std::move(acknowledged), largest));
                }
                return acknowledgements;
            }

            /**
             * @brief 让本端从此不再确认某个级别收到的包
             * @details 真实实现里「一条确认都没发出去」是会出现的（确认被丢、或本端攒着没发）；
             *          用它把某个空间的包永久留在对端的在途账里
             * @param level 要闭嘴的级别
             */
            void suppressAcknowledgements(const QuicEncryptionLevel level) noexcept
            {
                spaceOf(level).suppressesAcknowledgements = true;
            }

            /**
             * @brief 撤销上面的抑制：这个空间恢复回 ACK
             * @details 抑制与恢复成对使用，用来把「一段时期不确认」夹在用例中间。
             * @param level 要恢复的加密级别
             */
            void resumeAcknowledgements(const QuicEncryptionLevel level) noexcept
            {
                spaceOf(level).suppressesAcknowledgements = false;
            }

            /**
             * @brief 只把某个级别已收到的包再确认一次，不管有没有新包要确认
             * @details 重复 ACK 是合法且常见的（周期性确认）。本端用它来走「确认本身就判丢」那条不依赖
             *          定时器的路（RFC 9002 §A.7 的 OnAckReceived 第 5 步是无条件的）
             * @param level 用哪个级别发，同时决定用哪个空间与哪套密钥
             * @return std::vector<std::uint8_t> 一条只含 ACK 的数据报
             */
            [[nodiscard]] std::vector<std::uint8_t> buildRepeatedAcknowledgement(const QuicEncryptionLevel level)
            {
                ClientSpace &space = spaceOf(level);
                return makeAcknowledgementDatagram(level, space.receivedPacketNumbers, *space.largestReceived);
            }

            /**
             * @brief 手工发一条只含 PING 的包
             * @details 用来让服务端「解得开对端的 Handshake 报文」，从而脱离 §8.1 的反放大额度；
             *          它自己也是触发确认的包，服务端必须回一条确认。
             * @param level 用哪个级别发（同时决定空间与密钥）
             * @return std::vector<std::uint8_t> 一条数据报
             */
            [[nodiscard]] std::vector<std::uint8_t> buildPing(const QuicEncryptionLevel level)
            {
                std::string frames;
                appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
                return buildDatagram(level, frames);
            }

            /**
             * @brief 手工发一条 PING 之外全是 PADDING 的包
             * @details PADDING 就是裸零字节（§19.1）：ACK 被压住时用它在服务端把反放大额度
             *          按「已收字节 × 3」撑开（§8.1），好让整条长航班发得出去
             * @param level 用哪个级别发（同时决定空间与密钥）
             * @param paddingByteLength PADDING 字节数；连同包头开销合计不得超过数据报上限
             * @return std::vector<std::uint8_t> 一条完整的 UDP 净字节
             */
            [[nodiscard]] std::vector<std::uint8_t> buildPaddedPing(const QuicEncryptionLevel level, const std::size_t paddingByteLength)
            {
                std::string frames;
                appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
                frames.append(paddingByteLength, '\0');
                return buildDatagram(level, frames);
            }

            /**
             * @brief 手工发一条只含 ACK 的包，确认服务端的某个包号
             * @details 与 `buildAcknowledgements` 的区别是完全由用例指定确认值，用来单点验证
             *          「确认到第几包才发 DONE」这类判据。
             * @param level 用哪个级别发（同时决定用哪个空间与哪套密钥）
             * @param acknowledgedPacketNumber 要确认的最大包号
             * @param acknowledgeEverythingBeforeToo 是否把 0 到该包号之间的全部包一并确认
             */
            void acknowledgeServerPacket(const QuicEncryptionLevel level, const std::uint64_t acknowledgedPacketNumber, const bool acknowledgeEverythingBeforeToo = false)
            {
                QuicAcknowledgementFrame acknowledgement;
                acknowledgement.largestAcknowledgedPacketNumber = acknowledgedPacketNumber;
                acknowledgement.ranges                          = {acknowledgeEverythingBeforeToo ? QuicAcknowledgementRange{0, acknowledgedPacketNumber}
                                                                                                  : QuicAcknowledgementRange{acknowledgedPacketNumber, acknowledgedPacketNumber}};
                std::string frames;
                appendQuicFrame(frames, QuicFrame{acknowledgement});
                m_lastSentAcknowledgement = buildDatagram(level, frames);
            }

            [[nodiscard]] const std::vector<std::uint8_t> &lastSentAcknowledgement() const noexcept
            {
                return m_lastSentAcknowledgement;
            }

            /**
             * @brief 手工发一条带任意帧序列的数据报
             * @details 流与流量控制的用例要用它把 STREAM、MAX_DATA、RESET_STREAM 这类帧打到服务端，
             *          而 `buildFlight` 那几条通道都只发握手字节
             * @param level 用哪个级别发（同时决定空间与密钥）
             * @param frames 已经编好的明文帧序列
             * @return std::vector<std::uint8_t> 一条完整的 UDP 净字节
             */
            [[nodiscard]] std::vector<std::uint8_t> buildDatagramWith(const QuicEncryptionLevel level, const std::string &frames)
            {
                return buildDatagram(level, frames);
            }

            /// 服务端发来的流数据按到达顺序拼起来的文本
            [[nodiscard]] const std::string &serverStreamText() const noexcept
            {
                return m_serverStreamText;
            }

            /// 服务端每个 STREAM 帧带的区间，按到达顺序（重发用例看它有没有出现两次）
            [[nodiscard]] const std::vector<QuicStreamRange> &serverStreamRanges() const noexcept
            {
                return m_serverStreamRanges;
            }

            /// 服务端发过带 FIN 的 STREAM 帧的条数
            [[nodiscard]] std::size_t serverStreamFinalCount() const noexcept
            {
                return m_serverStreamFinalCount;
            }

            /// 服务端最近一条 MAX_DATA 的连接级上限
            [[nodiscard]] const std::optional<std::uint64_t> &serverMaxData() const noexcept
            {
                return m_serverMaxData;
            }

            /// 服务端最近一条 MAX_STREAM_DATA 的流级上限
            [[nodiscard]] const std::optional<std::uint64_t> &serverMaxStreamData() const noexcept
            {
                return m_serverMaxStreamData;
            }

            /// 服务端 CONNECTION_CLOSE 里的错误码
            [[nodiscard]] const std::optional<std::uint64_t> &serverCloseErrorCode() const noexcept
            {
                return m_serverCloseErrorCode;
            }

            /// 服务端 CONNECTION_CLOSE 里那句原因（诊断用：断言失败时一眼看出收口是哪条判据触发的）
            [[nodiscard]] const std::string &serverCloseReasonPhrase() const noexcept
            {
                return m_serverCloseReasonPhrase;
            }

            /// 服务端发过的 NEW_CONNECTION_ID：序列号与标识本体，按到达顺序
            [[nodiscard]] const std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> &serverNewConnectionIds() const noexcept
            {
                return m_serverNewConnectionIds;
            }

            /// 服务端发过的 RETIRE_CONNECTION_ID 的序列号，按到达顺序
            [[nodiscard]] const std::vector<std::uint64_t> &serverRetiredConnectionIdSequences() const noexcept
            {
                return m_serverRetiredConnectionIdSequences;
            }

            /// 服务端发来的 PATH_CHALLENGE 的 8 字节数据，按到达顺序
            [[nodiscard]] const std::vector<std::array<std::uint8_t, kQuicPathValidationDataByteLength>> &serverPathChallenges() const noexcept
            {
                return m_serverPathChallenges;
            }

            /// 与 `serverNewConnectionIds()` 逐条对应的令牌（§19.15 里那条帧带来的 16 字节）
            [[nodiscard]] const std::vector<std::array<std::uint8_t, kQuicStatelessResetTokenByteLength>> &serverNewConnectionIdTokens() const noexcept
            {
                return m_serverNewConnectionIdTokens;
            }

            /**
             * @brief 服务端传输参数里那一份无状态重置令牌（§10.3 的 0x02 项）
             * @details 服务端把令牌配给「握手期选的那条标识」，客户端收下它才认得出服务端进程没了；
             *          这一格从 TLS 交出的对端参数里解，是替身专为这一条判据补的口子
             * @return std::optional<std::array<std::uint8_t, kQuicStatelessResetTokenByteLength>> 缺项时为空
             */
            [[nodiscard]] std::optional<std::array<std::uint8_t, kQuicStatelessResetTokenByteLength>> serverTransportParameterToken() const
            {
                const QuicDecodeExpected<QuicTransportParameters> decoded =
                        decodeQuicTransportParameters(m_tls->peerTransportParameters(), QuicTransportParameterSenderRole::Server);
                if (!decoded.has_value())
                {
                    return std::nullopt;
                }
                return decoded->statelessResetToken;
            }

            /// 服务端发来的 PATH_RESPONSE 的 8 字节数据，按到达顺序
            [[nodiscard]] const std::vector<std::array<std::uint8_t, kQuicPathValidationDataByteLength>> &serverPathResponses() const noexcept
            {
                return m_serverPathResponses;
            }

            /**
             * @brief 之后 consume 到的服务端数据报都按这个 ECN 取值计数；交空表示本端读不到那个字段
             * @details 这是替身唯一能表达的「中间节点做了什么」：给出 `kEcnCodepointCe` 就是本端标了
             *          ECT(0) 的包在路由器被染色，给出空则是 Windows 那类读不到 ECN 字段的平台——
             *          那种情况下本端不报计数（RFC 9000 §13.4.1 明确允许），服务端的 ACK 也就该是 0x02。
             * @param ecnCodepoint 每条数据报的 ECN 字段取值
             */
            void setIncomingEcnCodepoint(const std::optional<std::uint8_t> ecnCodepoint) noexcept
            {
                m_incomingEcnCodepoint = ecnCodepoint;
            }

            /**
             * @brief 服务端在某个空间的 ACK 里报的 ECN 计数
             * @details 空表示服务端那一帧是 0x02（不带计数）——它读不到 ECN 字段时就该这样
             * @param level 看哪个空间发来的确认（计数按空间各一份，§19.3.2）
             * @return std::optional<std::array<std::uint64_t, 3>> 依序是 ECT(0)、ECT(1)、CE 的累计条数
             */
            [[nodiscard]] const std::optional<std::array<std::uint64_t, 3>> &serverReportedEcnCounts(const QuicEncryptionLevel level) const noexcept
            {
                return m_serverReportedEcnCounts[spaceIndexOf(level)];
            }

            /**
             * @brief 收一条服务端数据报：逐包解密、记账、把 CRYPTO 字节按级别喂给 TLS
             * @param datagram 服务端产出的一条数据报
             */
            void consume(const std::vector<std::uint8_t> &datagram)
            {
                const std::span<const std::uint8_t> bytes(datagram);
                std::size_t                         offset = 0;
                while (offset < bytes.size())
                {
                    const auto remainder = bytes.subspan(offset);
                    // 短头没有长度字段：服务端发来的 1-RTT 包里目的标识是本端自报的那一条
                    const auto decodedHeader = decodeQuicPacketHeader(remainder, m_sourceConnectionId.size());
                    if (!decodedHeader.has_value() || decodedHeader->packetByteCount == 0 || offset + decodedHeader->packetByteCount > bytes.size())
                    {
                        return;
                    }
                    consumePacket(remainder, *decodedHeader);
                    offset += decodedHeader->packetByteCount;
                }
                // 真实实现是「喂到就推进」：ServerHello 一被处理完就有 Handshake 密钥，
                // 同一批里紧跟着的 Handshake 包才解得开
                std::ignore = m_tls->drive();
                adoptKeys();
            }

            /// 收到过的 PING 帧数：探测超时后没有可重发的东西时就该靠它续命
            [[nodiscard]] std::size_t pingFrameCount() const noexcept
            {
                return m_pingFrameCount;
            }

            /// 本端解出来的服务端某个级别的包条数（重发与确认的用例按它挑确认值）
            [[nodiscard]] std::size_t serverReceivedPacketCount(const QuicEncryptionLevel level) const noexcept
            {
                return spaceOf(level).receivedPacketNumbers.size();
            }

            /**
             * @brief 本端 TLS 握手是否已完成
             * @details 直接问 TLS 胶水层，不看包数或帧数——握手完成的判据只在那一层成立。
             * @return bool 已完成为 true
             */
            [[nodiscard]] bool isHandshakeCompleted() const noexcept
            {
                return m_tls->isHandshakeCompleted();
            }

            /// 服务端 ACK 帧里的最大确认值，取最后一次看到的
            [[nodiscard]] const std::optional<std::uint64_t> &largestServerAcknowledged() const noexcept
            {
                return m_largestServerAcknowledged;
            }

            /// 服务端 ACK 帧里的延迟字段（线上值）
            [[nodiscard]] const std::optional<std::uint64_t> &serverAcknowledgementDelay() const noexcept
            {
                return m_serverAcknowledgementDelay;
            }

            /// 收到过的 HANDSHAKE_DONE 帧数：整轮只该是 0 或 1
            [[nodiscard]] std::size_t handshakeDoneFrameCount() const noexcept
            {
                return m_handshakeDoneFrameCount;
            }

            /// 首次见到 HANDSHAKE_DONE 时所在的加密级别：它是 1-RTT 帧，落在别的级别就是错的
            [[nodiscard]] const std::optional<QuicEncryptionLevel> &handshakeDoneLevel() const noexcept
            {
                return m_handshakeDoneLevel;
            }

            /**
             * @brief 本端是否收到过对端的 CONNECTION_CLOSE
             * @details 收口原因与错误码另有字段存，这里只回答「有没有」这一问。
             * @return bool 收到过为 true
             */
            [[nodiscard]] bool sawConnectionClose() const noexcept
            {
                return m_sawConnectionClose;
            }

            /// @return std::size_t 本端交给 TLS 的某个级别握手字节数
            [[nodiscard]] std::size_t serverCryptoByteCount(const QuicEncryptionLevel level) const noexcept
            {
                return spaceOf(level).receivedCryptoByteCount;
            }

        private:
            /// 级别 → 空间下标：0-RTT 借用 Initial 的空间（RFC 9000 §17.2.3）
            [[nodiscard]] static std::size_t spaceIndexOf(const QuicEncryptionLevel level) noexcept
            {
                switch (level)
                {
                    case QuicEncryptionLevel::Initial:
                    case QuicEncryptionLevel::ZeroRtt:
                        return 0;
                    case QuicEncryptionLevel::Handshake:
                        return 1;
                    case QuicEncryptionLevel::Application:
                        return 2;
                }
                return 0;
            }

            [[nodiscard]] ClientSpace &spaceOf(const QuicEncryptionLevel level) noexcept
            {
                return m_spaces[spaceIndexOf(level)];
            }

            [[nodiscard]] const ClientSpace &spaceOf(const QuicEncryptionLevel level) const noexcept
            {
                return m_spaces[spaceIndexOf(level)];
            }

            /// 这条报文是不是本端故意不看的：整级丢弃、整级黑洞，或只挑掉某个级别的某一个包号
            [[nodiscard]] bool isPacketToSkip(const QuicEncryptionLevel level, const std::uint64_t packetNumber) const noexcept
            {
                if (level == QuicEncryptionLevel::Handshake && m_dropsAllHandshakePackets)
                {
                    return true;
                }
                if (m_blackholedLevel == level)
                {
                    return true;
                }
                return level == m_skippedPacketLevel && m_skippedPacketNumbers.contains(packetNumber);
            }

            void consumePacket(const std::span<const std::uint8_t> remainder, const QuicPacketHeader &header)
            {
                const std::optional<QuicEncryptionLevel> level = levelOf(header);
                if (!level.has_value())
                {
                    return;
                }
                ClientSpace &space = spaceOf(*level);
                if (!space.readKeys.has_value())
                {
                    return;
                }
                if (header.isLongHeader && !header.sourceConnectionId.empty())
                {
                    m_serverConnectionId = std::vector<std::uint8_t>(header.sourceConnectionId.begin(), header.sourceConnectionId.end());
                }
                std::vector<std::uint8_t>     working(remainder.begin(), remainder.begin() + static_cast<std::ptrdiff_t>(header.packetByteCount));
                const std::span<std::uint8_t> packet(working);
                const auto                    sample = extractQuicHeaderProtectionSample(packet, header);
                if (!sample.has_value())
                {
                    return;
                }
                const QuicHeaderProtectionMask mask     = generateQuicHeaderProtectionMask(*space.readKeys, *sample);
                const auto                     unmasked = removeQuicHeaderProtection(packet, header, mask);
                if (!unmasked.has_value())
                {
                    return;
                }
                QuicPacketHeader refreshed = header;
                if (!refreshQuicPacketHeader(refreshed, *unmasked, packet).has_value())
                {
                    return;
                }
                const std::size_t headerByteCount = refreshed.packetNumberOffset + refreshed.packetNumberByteCount;
                if (packet.size() <= headerByteCount + kQuicAuthenticationTagByteLength)
                {
                    return;
                }
                std::vector<std::uint8_t> plaintext(packet.size() - headerByteCount - kQuicAuthenticationTagByteLength);
                // 包号在线上是截断的，而且中间可能有整包被丢弃，必须按 §A.3 还原而不是自己数序号
                const std::uint64_t packetNumber = restoreQuicPacketNumber(space.largestReceived.value_or(0), refreshed.packetNumber, refreshed.packetNumberByteCount);
                if (isPacketToSkip(*level, packetNumber))
                {
                    return;
                }
                const QuicPacketKeys *reading           = &*space.readKeys;
                bool                  opensWithNextKeys = false;
                if (*level == QuicEncryptionLevel::Application && refreshed.isKeyPhaseBitSet != space.isReadKeyPhaseSet)
                {
                    // 同一个相位位被前后两代密钥共用，只有包号能分「对端刚更新」与「晚到的旧包」（§6.5）
                    const bool looksNewer = !space.largestReceived.has_value() || packetNumber > *space.largestReceived;
                    if (looksNewer && space.nextReadKeys.has_value())
                    {
                        reading           = &*space.nextReadKeys;
                        opensWithNextKeys = true;
                    } else if (!looksNewer && space.previousReadKeys.has_value())
                    {
                        reading = &*space.previousReadKeys;
                    } else
                    {
                        return;
                    }
                }
                const auto opened = openQuicProtectedPayload(plaintext, *reading, packetNumber, packet.subspan(0, headerByteCount), packet.subspan(headerByteCount));
                if (!opened.has_value())
                {
                    return;
                }
                if (opensWithNextKeys)
                {
                    // 解开了就认这次更新：读侧换代，发侧若还没跟上就一并推进（§6.2）
                    space.previousReadKeys  = std::move(space.readKeys);
                    space.readKeys          = std::move(space.nextReadKeys);
                    space.nextReadKeys      = deriveQuicUpdatedPacketKeys(*space.readKeys);
                    space.isReadKeyPhaseSet = !space.isReadKeyPhaseSet;
                    m_sawServerKeyUpdate    = true;
                    if (space.isSendKeyPhaseSet != space.isReadKeyPhaseSet && space.nextWriteKeys.has_value())
                    {
                        space.writeKeys         = std::move(space.nextWriteKeys);
                        space.nextWriteKeys     = deriveQuicUpdatedPacketKeys(*space.writeKeys);
                        space.isSendKeyPhaseSet = space.isReadKeyPhaseSet;
                    }
                }
                m_sawServerKeyPhase = refreshed.isKeyPhaseBitSet;
                plaintext.resize(*opened);
                // 计数只在「这一包是新的」时走：重复收到的包不重复计（RFC 9000 §13.4.1 的最后一句），
                // 而一条数据报只有一个 IP 头，合包里的每个包都吃同一个取值（§13.4.1 要求合包标记一致）
                if (space.receivedPacketNumbers.insert(packetNumber).second && m_incomingEcnCodepoint.has_value())
                {
                    space.isEcnFieldReadable = true;
                    if (*m_incomingEcnCodepoint == Platform::kEcnCodepointEctZero)
                    {
                        ++space.receivedEcnCounts[0];
                    } else if (*m_incomingEcnCodepoint == Platform::kEcnCodepointEctOne)
                    {
                        ++space.receivedEcnCounts[1];
                    } else if (*m_incomingEcnCodepoint == Platform::kEcnCodepointCe)
                    {
                        ++space.receivedEcnCounts[2];
                    }
                }
                if (!space.largestReceived.has_value() || packetNumber > *space.largestReceived)
                {
                    space.largestReceived = packetNumber;
                }

                const auto frames = decodeQuicFrames(std::span<const std::uint8_t>(plaintext));
                if (!frames.has_value())
                {
                    // 解不出帧的包仍然算「收到过」：STREAM 这类帧本来就是触发确认的
                    space.isAcknowledgementPending = true;
                    return;
                }
                for (const QuicFrame &frame: *frames)
                {
                    observeFrame(frame, *level);
                    if (!std::holds_alternative<QuicAcknowledgementFrame>(frame) && !std::holds_alternative<QuicPaddingFrame>(frame))
                    {
                        space.isAcknowledgementPending = true;
                    }
                }
            }

            /// 按偏移把握手字节续上：重叠的重传剪掉、早到的先缓存，接上了才交给 TLS（真实对端都这么做）
            void acceptCryptoBytes(ClientSpace &space, const QuicEncryptionLevel level, std::uint64_t offset, std::span<const std::uint8_t> bytes)
            {
                if (offset < space.receivedCryptoByteCount)
                {
                    const std::size_t alreadyReceivedByteCount = static_cast<std::size_t>(space.receivedCryptoByteCount - offset);
                    if (alreadyReceivedByteCount >= bytes.size())
                    {
                        return;
                    }
                    offset += alreadyReceivedByteCount;
                    bytes = bytes.subspan(alreadyReceivedByteCount);
                }
                if (bytes.empty())
                {
                    return;
                }
                if (offset > space.receivedCryptoByteCount)
                {
                    space.laterCryptoFragments.emplace(offset, std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
                    return;
                }
                m_tls->feedHandshakeData(level, bytes);
                space.receivedCryptoByteCount += bytes.size();
                for (auto fragment = space.laterCryptoFragments.find(space.receivedCryptoByteCount); fragment != space.laterCryptoFragments.end();
                     fragment      = space.laterCryptoFragments.find(space.receivedCryptoByteCount))
                {
                    m_tls->feedHandshakeData(level, fragment->second);
                    space.receivedCryptoByteCount += fragment->second.size();
                    space.laterCryptoFragments.erase(fragment);
                }
            }

            void observeFrame(const QuicFrame &frame, const QuicEncryptionLevel level)
            {
                // §19 表 3 的 Pkts 列：这一段帧（0x04/0x05、0x08–0x1a、0x1e）在表里都不含 I 与 H，
                // 也就是 Initial 与 Handshake 空间里一律不许出现。放错空间的帧，真实对端（aioquic 实测）
                // 会直接判 PROTOCOL_VIOLATION，因此本端一律当失败处理。本替身没有 0-RTT 空间，
                // 因此「不许出现在 I/H」与「只许出现在 1-RTT」在这里是同一件事
                const std::uint64_t frameType         = quicFrameTypeValue(frame);
                const bool          isOneRttOnlyFrame = frameType == 0x04U || frameType == 0x05U || frameType == 0x1eU || (frameType >= 0x08U && frameType <= 0x1aU);
                if (isOneRttOnlyFrame && level != QuicEncryptionLevel::Application)
                {
                    ADD_FAILURE() << "帧类型 " << frameType << " 出现在级别序号 " << static_cast<int>(level) << " 的包里：这类帧只许在 1-RTT 包里出现（RFC 9000 §19 表 3）";
                }
                if (const auto *crypto = std::get_if<QuicCryptoFrame>(&frame); crypto != nullptr)
                {
                    acceptCryptoBytes(spaceOf(level), level, crypto->offset, crypto->data);
                } else if (const auto *acknowledgement = std::get_if<QuicAcknowledgementFrame>(&frame); acknowledgement != nullptr)
                {
                    m_largestServerAcknowledged  = acknowledgement->largestAcknowledgedPacketNumber;
                    m_serverAcknowledgementDelay = acknowledgement->acknowledgementDelay;
                    m_serverReportedEcnCounts[spaceIndexOf(level)] =
                            acknowledgement->hasEcnCounts ? std::optional<std::array<std::uint64_t, 3>>{acknowledgement->ecnCounts} : std::nullopt;
                } else if (std::holds_alternative<QuicHandshakeDoneFrame>(frame))
                {
                    ++m_handshakeDoneFrameCount;
                    if (!m_handshakeDoneLevel.has_value())
                    {
                        m_handshakeDoneLevel = level;
                    }
                } else if (const auto *close = std::get_if<QuicConnectionCloseFrame>(&frame); close != nullptr)
                {
                    m_sawConnectionClose   = true;
                    m_serverCloseErrorCode = close->errorCode;
                    m_serverCloseReasonPhrase.assign(close->reasonPhrase.begin(), close->reasonPhrase.end());
                } else if (std::holds_alternative<QuicPingFrame>(frame))
                {
                    ++m_pingFrameCount;
                } else if (const auto *stream = std::get_if<QuicStreamFrame>(&frame); stream != nullptr)
                {
                    m_serverStreamText.append(stream->data.begin(), stream->data.end());
                    m_serverStreamRanges.push_back(QuicStreamRange{stream->streamId, stream->offset, stream->offset + stream->data.size(), stream->isFinal});
                    if (stream->isFinal)
                    {
                        ++m_serverStreamFinalCount;
                    }
                } else if (const auto *maxData = std::get_if<QuicMaxDataFrame>(&frame); maxData != nullptr)
                {
                    m_serverMaxData = maxData->maximumData;
                } else if (const auto *maxStreamData = std::get_if<QuicMaxStreamDataFrame>(&frame); maxStreamData != nullptr)
                {
                    m_serverMaxStreamData = maxStreamData->maximumStreamData;
                } else if (const auto *newConnectionId = std::get_if<QuicNewConnectionIdFrame>(&frame); newConnectionId != nullptr)
                {
                    // 标识与令牌都是指向报文缓冲的视图：记下来就得拷一份（缓冲随下一次收包就被覆盖）
                    m_serverNewConnectionIds.emplace_back(newConnectionId->sequenceNumber,
                                                          std::vector<std::uint8_t>(newConnectionId->connectionId.begin(), newConnectionId->connectionId.end()));
                    std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> recordedToken{};
                    std::copy_n(newConnectionId->statelessResetToken.begin(), recordedToken.size(), recordedToken.begin());
                    m_serverNewConnectionIdTokens.push_back(recordedToken);
                } else if (const auto *retireConnectionId = std::get_if<QuicRetireConnectionIdFrame>(&frame); retireConnectionId != nullptr)
                {
                    m_serverRetiredConnectionIdSequences.push_back(retireConnectionId->sequenceNumber);
                } else if (const auto *pathChallenge = std::get_if<QuicPathChallengeFrame>(&frame); pathChallenge != nullptr)
                {
                    m_serverPathChallenges.push_back(pathChallenge->data);
                } else if (const auto *pathResponse = std::get_if<QuicPathResponseFrame>(&frame); pathResponse != nullptr)
                {
                    m_serverPathResponses.push_back(pathResponse->data);
                }
            }

            /// 推进 TLS 并把它交出的握手字节按顺序拼成一整段（取走即出队，本端后续没有它们）
            [[nodiscard]] std::vector<std::uint8_t> takeHandshakeBytes()
            {
                std::ignore = m_tls->drive();
                std::vector<std::uint8_t> handshakeBytes;
                while (const auto record = m_tls->takeOutboundRecord())
                {
                    handshakeBytes.insert(handshakeBytes.end(), record->data.begin(), record->data.end());
                }
                return handshakeBytes;
            }

            [[nodiscard]] std::vector<std::uint8_t> makeCryptoDatagram(const QuicEncryptionLevel level, const std::uint64_t offset, const std::vector<std::uint8_t> &data)
            {
                QuicCryptoFrame crypto;
                crypto.offset = offset;
                crypto.data   = data;
                std::string frames;
                appendQuicFrame(frames, QuicFrame{crypto});
                return buildDatagram(level, frames);
            }

            /**
             * @brief 按给定的包号集合编一条只含 ACK 的包
             * @param level 用哪个级别发，同时决定空间与密钥
             * @param acknowledged 要确认的包号集合
             * @param largest 帧里的最大确认值
             * @return std::vector<std::uint8_t> 一条完整的 UDP 净字节
             */
            [[nodiscard]] std::vector<std::uint8_t> makeAcknowledgementDatagram(const QuicEncryptionLevel level, const std::set<std::uint64_t> &acknowledged,
                                                                                const std::uint64_t largest)
            {
                QuicAcknowledgementFrame acknowledgement;
                acknowledgement.largestAcknowledgedPacketNumber = largest;
                // 包号交给本端的区间集合去折：与真实实现走同一个函数，替身不必另写一套折叠
                QuicReceivedPacketNumbers tracked;
                for (const std::uint64_t packetNumber: acknowledged)
                {
                    static_cast<void>(tracked.insert(packetNumber));
                }
                acknowledgement.ranges   = buildQuicAcknowledgementRanges(tracked, largest);
                const ClientSpace &space = spaceOf(level);
                if (space.isEcnFieldReadable)
                {
                    // 读得到才报（RFC 9000 §13.4.1）：报一份全 0 会让服务端把一条好路判成不支持 ECN
                    acknowledgement.ecnCounts    = space.receivedEcnCounts;
                    acknowledgement.hasEcnCounts = true;
                }
                std::string frames;
                appendQuicFrame(frames, QuicFrame{acknowledgement});
                return buildDatagram(level, frames);
            }

            /**
             * @brief 把一条数据报的明文帧序列封成包：长头按级别定类型，1-RTT 用短头
             * @param level 本包用的加密级别，同时决定空间与密钥
             * @param frames 明文帧序列
             * @return std::vector<std::uint8_t> 一条完整的 UDP 净字节
             */
            [[nodiscard]] std::vector<std::uint8_t> buildDatagram(const QuicEncryptionLevel level, const std::string &frames)
            {
                ClientSpace                     &space = spaceOf(level);
                const std::vector<std::uint8_t> &destination =
                        !m_destinationOverride.empty() ? m_destinationOverride : (m_serverConnectionId.empty() ? kOriginalDestinationConnectionId : m_serverConnectionId);
                QuicOutboundPacket packet;
                packet.isLongHeader            = level != QuicEncryptionLevel::Application;
                packet.isKeyPhaseBitSet        = space.isSendKeyPhaseSet;
                packet.longPacketType          = level == QuicEncryptionLevel::Initial ? QuicLongPacketType::Initial : QuicLongPacketType::Handshake;
                packet.destinationConnectionId = destination;
                packet.sourceConnectionId      = m_sourceConnectionId;
                packet.packetNumber            = space.nextPacketNumber++;
                packet.packetNumberByteCount   = 1;
                packet.frames                  = asBytes(frames);

                std::string datagram;
                appendQuicPacket(datagram, packet, *space.writeKeys);
                return std::vector<std::uint8_t>(datagram.begin(), datagram.end());
            }

            std::vector<std::uint8_t>       m_sourceConnectionId;           ///< 本端签发的连接标识
            std::vector<std::uint8_t>       m_serverConnectionId{};         ///< 从服务端 Initial 的源标识学到的目的标识
            std::vector<std::uint8_t>       m_lastSentAcknowledgement{};    ///< 最近手工发出的那条只含 ACK 的包
            std::array<ClientSpace, 3>      m_spaces{};                     ///< Initial、Handshake、Application 三个包号空间
            std::unique_ptr<QuicTlsContext> m_tls;                          ///< 客户端 TLS 上下文
            std::optional<std::uint64_t>    m_largestServerAcknowledged{};  ///< 服务端 ACK 到的最大包号
            std::optional<std::uint64_t>    m_serverAcknowledgementDelay{}; ///< 服务端 ACK 的延迟字段
            std::size_t                     m_handshakeDoneFrameCount{0};   ///< 收到过的 HANDSHAKE_DONE 帧数
            /// 首次见到 HANDSHAKE_DONE 的加密级别（1-RTT 才算对，§19 帧表的 Protection 列只有 1）
            std::optional<QuicEncryptionLevel> m_handshakeDoneLevel{};
            std::vector<std::uint8_t>          m_destinationOverride{};                            ///< 非空时覆盖发出包的目的标识
            bool                               m_sawConnectionClose{false};                        ///< 是否收到过 CONNECTION_CLOSE
            bool                               m_dropsAllHandshakePackets{false};                  ///< 是否把 Handshake 级报文一律不看
            std::set<std::uint64_t>            m_skippedPacketNumbers{};                           ///< 要跳过的包号集合，空表示不挑
            QuicEncryptionLevel                m_skippedPacketLevel{QuicEncryptionLevel::Initial}; ///< 上面那批包号属于哪个级别
            std::optional<QuicEncryptionLevel> m_blackholedLevel{};                                ///< 这个级别的报文一律当作在路上丢了，空表示不黑洞
            std::size_t                        m_pingFrameCount{0};                                ///< 收到过的 PING 帧数
            bool                               m_sawServerKeyUpdate{false};                        ///< 本端是否被迫提升过读密钥代际
            bool                               m_sawServerKeyPhase{false};                         ///< 服务端最近一包带的相位位
            std::string                        m_serverStreamText{};                               ///< 服务端发来的流数据，按到达顺序拼起来
            std::vector<QuicStreamRange>       m_serverStreamRanges{};                             ///< 服务端每个 STREAM 帧带的区间
            std::size_t                        m_serverStreamFinalCount{0};                        ///< 服务端发过带 FIN 的 STREAM 帧条数
            std::optional<std::uint64_t>       m_serverMaxData{};                                  ///< 服务端最近一条 MAX_DATA 的上限
            std::optional<std::uint64_t>       m_serverMaxStreamData{};                            ///< 服务端最近一条 MAX_STREAM_DATA 的上限
            std::optional<std::uint64_t>       m_serverCloseErrorCode{};                           ///< 服务端 CONNECTION_CLOSE 的错误码
            std::string                        m_serverCloseReasonPhrase{};                        ///< 服务端 CONNECTION_CLOSE 的原因文案（诊断用）
            /// 服务端发来的 NEW_CONNECTION_ID（序列号 + 标识），按到达顺序
            std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> m_serverNewConnectionIds{};
            /// 服务端发来的 RETIRE_CONNECTION_ID 序列号，按到达顺序
            std::vector<std::uint64_t> m_serverRetiredConnectionIdSequences{};
            /// 与 `m_serverNewConnectionIds` 逐条对应的令牌（§10.3.1 的比对对象）
            std::vector<std::array<std::uint8_t, kQuicStatelessResetTokenByteLength>> m_serverNewConnectionIdTokens{};
            /// 服务端发来的 PATH_CHALLENGE 的 8 字节数据，按到达顺序（迁移用例按它回 PATH_RESPONSE）
            std::vector<std::array<std::uint8_t, kQuicPathValidationDataByteLength>> m_serverPathChallenges{};
            /// 服务端发来的 PATH_RESPONSE 的 8 字节数据，按到达顺序
            std::vector<std::array<std::uint8_t, kQuicPathValidationDataByteLength>> m_serverPathResponses{};
            /// 「网络」给本端读到的 ECN 字段取值，空表示这个平台读不到；每条数据报都按它计（§13.4.1）
            std::optional<std::uint8_t> m_incomingEcnCodepoint{};
            /// 服务端各空间 ACK 里报的三个 ECN 计数；该空间最近一帧不带计数时为空
            std::array<std::optional<std::array<std::uint64_t, 3>>, 3> m_serverReportedEcnCounts{};
        };

        /**
         * @brief 造一份服务端配置
         * @param tlsContext 服务端 SSL 上下文
         * @param peerConnectionId 回包要打的目的地标识，默认就是客户端自报的那个
         * @param maximumIdleTimeoutMilliseconds 本端宣告的 max_idle_timeout；默认 0 表示不宣告，
         *        免得空闲超时定时器混进那些只盯着丢包与拥塞的用例（§18.2）
         * @return QuicConnectionCoreConfiguration 填好的配置
         */
        QuicConnectionCoreConfiguration makeServerConfiguration(SSL_CTX &tlsContext, std::vector<std::uint8_t> peerConnectionId = kClientConnectionId,
                                                                const std::uint64_t maximumIdleTimeoutMilliseconds = 0)
        {
            QuicConnectionCoreConfiguration configuration;
            configuration.tlsContext                                             = &tlsContext;
            configuration.localConnectionId                                      = kServerConnectionId;
            configuration.peerConnectionId                                       = std::move(peerConnectionId);
            configuration.originalDestinationConnectionId                        = kOriginalDestinationConnectionId;
            configuration.transportParameters.initialMaximumData                 = 1048576;
            configuration.transportParameters.initialMaximumBidirectionalStreams = 1024;
            // 对端发起的流按这两档收：给够才让「越界」用例是越界而不是连额度都不知道
            configuration.transportParameters.initialMaximumStreamDataBidirectionalRemote = 4096;
            configuration.transportParameters.initialMaximumStreamDataUnidirectional      = 4096;
            configuration.transportParameters.initialMaximumUnidirectionalStreams         = 16;
            configuration.transportParameters.maximumIdleTimeoutMilliseconds              = maximumIdleTimeoutMilliseconds;
            return configuration;
        }

        /// @return 核心当前产出的全部待发数据报
        std::vector<std::vector<std::uint8_t>> drain(QuicConnectionCore &core)
        {
            std::vector<std::vector<std::uint8_t>> datagrams;
            while (const auto datagram = core.takeOutboundDatagram())
            {
                datagrams.emplace_back(datagram->bytes.begin(), datagram->bytes.end());
            }
            return datagrams;
        }

        /**
         * @brief 取核心当前产出的全部待发数据报，连本端给它们标的 ECN 取值一起留下
         * @details ECN 的发送侧判据就落在这条通道上：`drain` 把那一格丢掉了，用它才看得见
         * @param core 服务端状态机
         * @return std::vector<QuicOutboundDatagram> 每条数据报连同它的 ECN 标记
         */
        std::vector<QuicOutboundDatagram> drainMarked(QuicConnectionCore &core)
        {
            std::vector<QuicOutboundDatagram> datagrams;
            while (const auto datagram = core.takeOutboundDatagram())
            {
                datagrams.emplace_back(std::move(*datagram));
            }
            return datagrams;
        }

        /**
         * @brief 这一批出站数据报里最大的那条有多大
         * @details 出站报文不许超过已确认的 PLPMTU，而路径 MTU 探针是唯一会超过 1200 的那一条，所以
         *          「最大的一条正好是待探的那一格」这一条判据同时钉住两件事：探针发出去了，且它的尺寸
         *          凑满了待探的那一格（凑不满就没有「这个尺寸走得通」这条证据）。
         */
        std::size_t largestDatagramByteLength(const std::vector<QuicOutboundDatagram> &datagrams)
        {
            std::size_t largest = 0;
            for (const QuicOutboundDatagram &datagram: datagrams)
            {
                largest = std::max(largest, datagram.bytes.size());
            }
            return largest;
        }

        /// 缺省 PROBE_TIMER 是 16 秒（RFC 8899 §5.1.1 那条 SHOULD 的下限），跨过它才允许发下一条探针
        constexpr Timestamp kPastProbeTimer{20LL * 1000 * 1000};

        /// §14.1 的「允许的最小最大数据报」：路径验证的挑战与回应都要求扩到这一格（§8.2.1/§8.2.2）
        constexpr std::size_t kSmallestAllowedMaximumDatagramByteLength = 1200;

        /// RFC 9002 §5.3 的 kInitialRtt（本仓 QuicRecovery 里同名常量的对表值，断言 §9.4 的重置用）
        constexpr std::chrono::milliseconds kInitialRoundTripTimeMilliseconds{333};

        /// 一轮往返里服务端出包的延迟：ACK 的延迟字段与 RTT 样本都以此为基准，取 1 毫秒便于口算
        constexpr Timestamp kServerSendLatency{1000};

        /**
         * @brief 跑一轮往返：客户端的飞行与 ACK 交给服务端，服务端的产出交回客户端
         * @details 客户端对上一轮收到的包回 ACK（真实对端的行为），因此服务端的发包记账会随轮次
         *          推进到「全部确认」。时刻按轮递增，RTT 样本才是正数。
         * @param core 服务端状态机
         * @param client 客户端替身
         * @param arrivalTime 本轮客户端报文到达服务端的时刻
         * @param leaveLargestUnacknowledged 转发给 `buildAcknowledgements`，用来故意留一包不确认
         */
        void exchange(QuicConnectionCore &core, InMemoryQuicClient &client, const Timestamp arrivalTime,
                      const std::optional<QuicEncryptionLevel> leaveLargestUnacknowledged = std::nullopt)
        {
            std::vector<std::vector<std::uint8_t>>       toServer         = client.buildFlight();
            const std::vector<std::vector<std::uint8_t>> acknowledgements = client.buildAcknowledgements(leaveLargestUnacknowledged);
            toServer.insert(toServer.end(), acknowledgements.begin(), acknowledgements.end());
            for (const auto &datagram: toServer)
            {
                ASSERT_TRUE(core.onDatagramReceived(datagram, arrivalTime).has_value());
            }
            core.drive(arrivalTime + kServerSendLatency);
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
        }

        /**
         * @brief 若干段流数据区间盖住的字节数
         * @details 用来判「每个偏移恰好到一次」：区间可能乱序到达，所以只加总不排重
         * @param ranges 区间列表
         * @return std::uint64_t 各段长度之和
         */
        std::uint64_t coveredStreamByteCount(const std::vector<QuicStreamRange> &ranges)
        {
            std::uint64_t total = 0;
            for (const QuicStreamRange &range: ranges)
            {
                total += range.endOffset - range.beginOffset;
            }
            return total;
        }

        /**
         * @brief 从偏移 0 开始的段有几条
         * @param ranges 区间列表
         * @return std::size_t 条数；补发正常时应当恰好一条
         */
        std::size_t headRangeCount(const std::vector<QuicStreamRange> &ranges)
        {
            std::size_t count = 0;
            for (const QuicStreamRange &range: ranges)
            {
                if (range.beginOffset == 0)
                {
                    ++count;
                }
            }
            return count;
        }

        /**
         * @brief 把握手固定跑到 Established：1-RTT 的用例都从这里起步
         * @param core 服务端状态机
         * @param client 客户端替身
         */
        void finishHandshake(QuicConnectionCore &core, InMemoryQuicClient &client)
        {
            exchange(core, client, Timestamp{0});
            for (int round = 1; round < 6 && !(client.isHandshakeCompleted() && core.phase() == QuicConnectionPhase::Established); ++round)
            {
                exchange(core, client, Timestamp{10000 * round});
            }
            ASSERT_TRUE(client.isHandshakeCompleted()) << "握手没跑完，1-RTT 的断言无从谈起";
            ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);
            // 最后一批收到的包先确认干净，免得用例开头就欠着一条 ACK、定时器还亮着。
            // 时刻要贴着上一轮：隔太久会把一个虚高的 RTT 样本喂进估算里，依赖 PTO 的断言就没法口算
            exchange(core, client, Timestamp{60000});
        }

        /**
         * @brief 把一条数据报交给服务端，并跑一轮产出
         * @param core 服务端状态机
         * @param datagram 客户端手工编出来的那一条
         * @param arrivalTime 到达时刻
         */
        void feed(QuicConnectionCore &core, const std::vector<std::uint8_t> &datagram, const Timestamp arrivalTime)
        {
            ASSERT_TRUE(core.onDatagramReceived(datagram, arrivalTime).has_value());
            core.drive(arrivalTime + kServerSendLatency);
        }

        /**
         * @brief 把一条数据报交给服务端，并声明它来自哪条对端路径（§9.3）
         * @details 路径标识对状态机是不透明的：用例直接造键，不必去造一个真地址再折算——
         *          折算那一步是外壳的事（`quicPathKeyOf`），这里验的是状态机按键做的账
         * @param core 服务端状态机
         * @param datagram 客户端手工编出来的那一条
         * @param arrivalTime 到达时刻
         * @param pathKey 这条数据报来的那条路径
         */
        void feedOnPath(QuicConnectionCore &core, const std::vector<std::uint8_t> &datagram, const Timestamp arrivalTime, const QuicPathKey &pathKey)
        {
            ASSERT_TRUE(core.onDatagramReceived(datagram, arrivalTime, std::nullopt, pathKey).has_value());
            core.drive(arrivalTime + kServerSendLatency);
        }

        /**
         * @brief 造一份与真实地址不相干的路径标识
         * @details 第一格模仿 `Core::InetAddress::canonicalBytes()` 的族号（真地址折出来不会是 0，
         *          全零留给「还没定路径」这一档），其余按种子填充
         */
        QuicPathKey makePathKey(const std::uint8_t seed)
        {
            QuicPathKey key{};
            key.front() = 6;
            key[1]      = seed;
            return key;
        }

        /**
         * @brief 把一条服务端产出的数据报交给客户端替身
         * @details 替身只认裸字节，所以这里把带路径标识的那份结构剥开、只转 bytes；
         *          路径标识由替身按来源地址自己判，不靠这条结构传。
         * @param client 客户端替身
         * @param datagram 服务端刚产出的数据报
         */
        void consumeOutbound(InMemoryQuicClient &client, const QuicOutboundDatagram &datagram)
        {
            client.consume(std::vector<std::uint8_t>(datagram.bytes.begin(), datagram.bytes.end()));
        }

        /**
         * @brief 对端广告一条带令牌的连接标识（§19.15）：重置用例里「令牌从哪来」的那条路
         * @details 传输参数里那一份只配给握手标识（且只有服务端能发，见 §18.2 的角色门），
         *          因此其余标识的令牌都从这条帧来
         * @param core 服务端状态机
         * @param client 客户端替身
         * @param sequence 序列号
         * @param retirePriorTo Retire Prior To 字段（0 表示不退休任何已有标识）
         * @param connectionId 标识本体
         * @param token 随它一起给的 16 字节无状态重置令牌
         * @param arrivalTime 到达时刻
         */
        void advertisePeerConnectionId(QuicConnectionCore &core, InMemoryQuicClient &client, const std::uint64_t sequence, const std::uint64_t retirePriorTo,
                                       const std::vector<std::uint8_t> &connectionId, const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> &token,
                                       const Timestamp arrivalTime)
        {
            QuicNewConnectionIdFrame frame;
            frame.sequenceNumber      = sequence;
            frame.retirePriorTo       = retirePriorTo;
            frame.connectionId        = connectionId;
            frame.statelessResetToken = std::span<const std::uint8_t>(token);
            std::string frames;
            appendQuicFrame(frames, QuicFrame{frame});
            feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), arrivalTime);
            for (const QuicOutboundDatagram &datagram: drainMarked(core))
            {
                consumeOutbound(client, datagram);
            }
        }

        /**
         * @brief 造一条「末 16 字节是指定令牌」的数据报
         * @details 重置的判据只看末尾那 16 字节（§10.3.1），前面的字节是随机的不可预测位；
         *          造得大一点（默认 60 字节）是让它同时长得像一条普通的 1-RTT 报文
         * @param token 末尾那份令牌
         * @param byteLength 整条数据报的字节数
         * @return std::vector<std::uint8_t> 数据报
         */
        std::vector<std::uint8_t> makeStatelessResetShapedDatagram(const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> &token, const std::size_t byteLength = 60)
        {
            std::vector<std::uint8_t> datagram(byteLength, 0x5AU);
            std::copy(token.begin(), token.end(), datagram.end() - static_cast<std::ptrdiff_t>(token.size()));
            return datagram;
        }

        /// @return 文本对应的字节 vector，造 STREAM 帧用
        std::vector<std::uint8_t> payloadBytes(const std::string_view text)
        {
            return std::vector<std::uint8_t>(text.begin(), text.end());
        }

        /**
         * @brief 编一条只带一个 STREAM 帧的数据报
         * @param client 客户端替身，取它的空间与密钥
         * @param level 用哪个级别发：验「流帧只能出现在 1-RTT 包里」时要故意发成 Initial
         * @param streamId 流号
         * @param offset 偏移
         * @param data 数据本体，调用期间必须活着
         * @param isFinal 是否带 FIN
         * @return std::vector<std::uint8_t> 一条完整的 UDP 净字节
         */
        std::vector<std::uint8_t> makeStreamDatagram(InMemoryQuicClient &client, const QuicEncryptionLevel level, const std::uint64_t streamId, const std::uint64_t offset,
                                                     const std::vector<std::uint8_t> &data, const bool isFinal)
        {
            QuicStreamFrame stream;
            stream.streamId = streamId;
            stream.offset   = offset;
            stream.data     = std::span<const std::uint8_t>(data);
            stream.isFinal  = isFinal;
            std::string frames;
            appendQuicFrame(frames, QuicFrame{stream});
            return client.buildDatagramWith(level, frames);
        }

        /**
         * @brief 补发之后把握手跑完：不再跳包，客户端的飞行该让双方都到位
         * @param core 服务端状态机
         * @param client 客户端替身
         */
        void finishAfterHandshakeGap(QuicConnectionCore &core, InMemoryQuicClient &client)
        {
            client.skipPacketNumber(QuicEncryptionLevel::Handshake, std::nullopt);
            for (int round = 2; round < 6; ++round)
            {
                exchange(core, client, Timestamp{10000 * round});
            }
            EXPECT_TRUE(client.isHandshakeCompleted()) << "补发之后握手仍没接上";
            EXPECT_EQ(core.phase(), QuicConnectionPhase::Established);
        }
    } // namespace

    /**
     * @brief 内存里跑完一次握手：服务端进入 Established，对端参数解出并过了绑定校验
     */
    TEST(QuicConnectionCore, CompletesHandshakeInMemory)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr) << "夹具证书加载失败";
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);

        std::vector<std::vector<std::uint8_t>> serverDatagrams;
        // 客户端可能在 consume 里就把手握完了，最后一条飞行要等下一轮 buildFlight 才发出去，
        // 所以循环条件两侧都看：只有双方都到位才算跑完
        for (int round = 0; round < 6 && !(client.isHandshakeCompleted() && core.phase() == QuicConnectionPhase::Established); ++round)
        {
            for (const auto &datagram: client.buildFlight())
            {
                ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{100 * round}).has_value());
                core.drive(Timestamp{100 * round + 5});
                const std::vector<std::vector<std::uint8_t>> produced = drain(core);
                serverDatagrams.insert(serverDatagrams.end(), produced.begin(), produced.end());
            }
            client.adoptKeys();
            for (const auto &datagram: serverDatagrams)
            {
                client.consume(datagram);
            }
            serverDatagrams.clear();
            client.adoptKeys();
        }

        ASSERT_TRUE(client.isHandshakeCompleted()) << "客户端没握上手，服务端产出的飞行有问题";
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Established);
        EXPECT_GT(client.serverCryptoByteCount(QuicEncryptionLevel::Initial), 0U);
        EXPECT_GT(client.serverCryptoByteCount(QuicEncryptionLevel::Handshake), 0U);

        const QuicTransportParameters *peerParameters = core.peerTransportParameters();
        ASSERT_NE(peerParameters, nullptr) << "参数没解出来，或 §7.3 的绑定校验没过";
        ASSERT_TRUE(peerParameters->initialSourceConnectionId.has_value());
        EXPECT_EQ(*peerParameters->initialSourceConnectionId, kClientConnectionId);
        EXPECT_EQ(peerParameters->initialMaximumData, 65536U);
        EXPECT_EQ(peerParameters->initialMaximumBidirectionalStreams, 128U);
    }

    /**
     * @brief 服务端产出的每条数据报都不能超过未做 PMTU 探测时的上限（RFC 9000 §14.1）
     */
    TEST(QuicConnectionCore, KeepsEveryOutboundDatagramWithinTheDefaultLimit)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        // 客户端可能在 consume 里就把手握完了，最后一条飞行要等下一轮 buildFlight 才发出去，
        // 所以循环条件两侧都看：只有双方都到位才算跑完
        for (int round = 0; round < 6 && !(client.isHandshakeCompleted() && core.phase() == QuicConnectionPhase::Established); ++round)
        {
            for (const auto &datagram: client.buildFlight())
            {
                ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{0}).has_value());
                core.drive(Timestamp{5});
            }
            client.adoptKeys();
            for (const auto &datagram: drain(core))
            {
                // 证书那条飞行远超 1200，必须被切成多个报文而不是一条大数据报
                EXPECT_LE(datagram.size(), 1200U) << "第 " << round << " 轮产出了超长数据报";
                client.consume(datagram);
            }
            client.adoptKeys();
        }
        ASSERT_TRUE(client.isHandshakeCompleted());
    }

    /**
     * @brief 作客户端时，第一个 Initial 要补到最小数据报尺寸，且不受反放大上限约束
     * @details 两件事在同一条判据里：§8.1 那条「最多回三倍已收字节」的上限是给服务端设的，客户端一条
     *          字节都还没收到就要出声，照它算连第一个包都发不出去；§14.1 又要求客户端把握手期的
     *          Initial 补到 1200 字节，否则服务端可以整条丢掉。两个方向各撤一次都能让本条变红：
     *          把上限也套到客户端头上 → 产不出任何数据报；去掉补足 → 产出不足 1200 字节的一条。
     */
    TEST(QuicConnectionCore, PadsClientInitialDatagramsAndIgnoresTheAmplificationLimit)
    {
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(clientContext.get(), nullptr) << "夹具证书加载失败";

        // 与服务端配置只差角色与两条连接标识：这里要的就是「同一个客户端挑的目的标识」这一份输入
        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*clientContext.get());
        configuration.role                            = QuicConnectionRole::Client;
        configuration.peerConnectionId                = kOriginalDestinationConnectionId;
        configuration.originalDestinationConnectionId = kOriginalDestinationConnectionId;

        QuicConnectionCore core(configuration);
        core.drive(Timestamp{0});
        const std::vector<std::vector<std::uint8_t>> produced = drain(core);
        ASSERT_FALSE(produced.empty()) << "一条字节都没收到就被反放大上限挡住了：客户端永远起不了握手";
        for (const std::vector<std::uint8_t> &datagram: produced)
        {
            EXPECT_EQ(datagram.size(), kQuicMaximumDatagramPayloadByteLength) << "握手期的 Initial 数据报没补足到最小尺寸（§14.1），服务端可以整条丢掉";
        }
    }

    /**
     * @brief 包号涨到 2 字节档之后，客户端 Initial 的补齐仍以真实包头为准
     * @details §17.1 的包号字段随包号从 1 字节涨到 4 字节。补齐算的是「1200 减包头再减帧」，
     *          包头若仍按 1 字节估，包号过 128 之后每条 Initial 都会多补 1 到 3 字节，
     *          既越过 §14.1 的 1200 整格，也让路径 MTU 探针与路径验证的同款补齐一起偏大。
     *          这里让客户端每收到一条 PING 就回一条只含 ACK 的 Initial——纯 ACK 不计拥塞在途，
     *          不必等确认就能把包号推过 128——再逐条断言产出恰好 1200 字节。
     */
    TEST(QuicConnectionCore, PadsClientInitialDatagramsWithWidePacketNumberFields)
    {
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(clientContext.get(), nullptr) << "夹具证书加载失败";

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*clientContext.get());
        configuration.role                            = QuicConnectionRole::Client;
        configuration.peerConnectionId                = kOriginalDestinationConnectionId;
        configuration.originalDestinationConnectionId = kOriginalDestinationConnectionId;

        QuicConnectionCore core(configuration);
        core.drive(Timestamp{0});
        ASSERT_FALSE(drain(core).empty()) << "客户端第一个 Initial 没发出来，后续包号无从推进";

        const QuicPacketKeys serverInitialWriteKeys = deriveQuicInitialPacketKeys(kOriginalDestinationConnectionId, QuicPacketDirection::ServerToClient);
        // Initial 的目的标识只认本端签发的那条或原始目的标识：夹具的 localConnectionId 是 kServerConnectionId
        const std::vector<std::uint8_t> clientConnectionId       = configuration.localConnectionId;
        const std::vector<std::uint8_t> serverSourceConnectionId = kUnknownConnectionId;
        // 140 轮足够把客户端 Initial 的包号从 0 推过 128（每轮至少涨一格）
        constexpr int kRoundCount        = 140;
        std::uint64_t serverPacketNumber = 0;
        Timestamp     now{1000};
        for (int round = 0; round < kRoundCount; ++round)
        {
            std::string frames;
            appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
            QuicOutboundPacket packet;
            packet.isLongHeader            = true;
            packet.longPacketType          = QuicLongPacketType::Initial;
            packet.version                 = kQuicVersion1;
            packet.destinationConnectionId = clientConnectionId;
            packet.sourceConnectionId      = serverSourceConnectionId;
            packet.packetNumber            = serverPacketNumber;
            packet.packetNumberByteCount   = quicPacketNumberByteCountFor(serverPacketNumber);
            packet.frames                  = asBytes(frames);
            ++serverPacketNumber;

            std::string datagram;
            appendQuicPacket(datagram, packet, serverInitialWriteKeys);
            ASSERT_TRUE(core.onDatagramReceived(std::vector<std::uint8_t>(datagram.begin(), datagram.end()), now).has_value());

            core.drive(now + kServerSendLatency);
            now += Timestamp{10000};
            const std::vector<std::vector<std::uint8_t>> produced = drain(core);
            ASSERT_FALSE(produced.empty()) << "第 " << round << " 轮客户端没回应，包号推不过 128";
            for (const std::vector<std::uint8_t> &producedDatagram: produced)
            {
                EXPECT_EQ(producedDatagram.size(), kQuicMaximumDatagramPayloadByteLength)
                        << "第 " << round << " 轮产出的 Initial 没按真实包号宽度补到 1200（§14.1），多补会让 PMTU 探针与路径验证的尺寸一起偏大";
            }
        }
    }

    /**
     * @brief 同一条数据报重复交来不能把握手字节喂给 TLS 第二次（§12.5）
     */
    TEST(QuicConnectionCore, IgnoresRetransmittedPackets)

    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore                           core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient                           client(*clientContext.get(), kClientConnectionId);
        const std::vector<std::vector<std::uint8_t>> clientFlight = client.buildFlight();
        ASSERT_FALSE(clientFlight.empty());

        ASSERT_TRUE(core.onDatagramReceived(clientFlight.front(), Timestamp{0}).has_value());
        core.drive(Timestamp{5});
        ASSERT_FALSE(drain(core).empty()) << "第一条 Initial 该有回音";

        // 同一份字节再来一遍：包号重复，必须整个丢掉，不能再喂 TLS 也不再产出
        ASSERT_TRUE(core.onDatagramReceived(clientFlight.front(), Timestamp{100}).has_value());
        core.drive(Timestamp{105});
        EXPECT_TRUE(drain(core).empty()) << "重复包被当成了新数据，TLS 会收到两遍 ClientHello";
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Handshaking);
    }

    /**
     * @brief 服务端要确认客户端交来的包，延迟字段按本端声明的指数换算
     */
    TEST(QuicConnectionCore, AcknowledgesTheClientFirstFlight)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore                           core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient                           client(*clientContext.get(), kClientConnectionId);
        const std::vector<std::vector<std::uint8_t>> clientFlight = client.buildFlight();
        ASSERT_FALSE(clientFlight.empty());

        ASSERT_TRUE(core.onDatagramReceived(clientFlight.front(), Timestamp{5000}).has_value());
        core.drive(Timestamp{10000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        // 客户端只发了包号 0 的 Initial，服务端 ACK 的最大确认值必须就是它
        ASSERT_TRUE(client.largestServerAcknowledged().has_value()) << "收了触发确认的包却没回 ACK，对端会一直重发";
        EXPECT_EQ(*client.largestServerAcknowledged(), 0U);
        // 5000 微秒按本端 ack_delay_exponent 3 编码：5000 >> 3 = 625（§19.3 的线上值是除过指数的）
        ASSERT_TRUE(client.serverAcknowledgementDelay().has_value());
        EXPECT_EQ(*client.serverAcknowledgementDelay(), 625U);
    }

    /**
     * @brief 目的标识不落在本连接上的报文静默丢弃：不报错也不产出
     */
    TEST(QuicConnectionCore, DiscardsPacketForUnknownDestinationConnectionId)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        // 密钥照旧、目的标识换成客户端另一条连接上的值：只有路由这一关会拦下它
        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        client.overrideDestinationConnectionId(kUnknownConnectionId);
        for (const auto &datagram: client.buildFlight())
        {
            EXPECT_TRUE(core.onDatagramReceived(datagram, Timestamp{0}).has_value());
        }
        core.drive(Timestamp{10});
        EXPECT_TRUE(drain(core).empty()) << "目的标识不合的包不该触发任何回包";
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Handshaking);
    }

    /**
     * @brief 垃圾字节与截断数据报既不能让状态机崩，也不能让它产出
     */
    TEST(QuicConnectionCore, DropsGarbageWithoutProducingAnything)
    {
        const FixtureContext serverContext = FixtureContext::server();
        ASSERT_NE(serverContext.get(), nullptr);
        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));

        // 一个看起来像长头的开头（版本 1、目的标识 8 字节）后面全接垃圾
        const std::vector<std::uint8_t> garbage = makeBytesFromHex("c40000000108112233445566778804" + std::string(64, 'f'));
        EXPECT_TRUE(core.onDatagramReceived(garbage, Timestamp{0}).has_value());
        EXPECT_TRUE(drain(core).empty());

        EXPECT_TRUE(core.onDatagramReceived({}, Timestamp{0}).has_value());
        EXPECT_TRUE(core.onDatagramReceived(std::span<const std::uint8_t>(garbage).subspan(0, 1), Timestamp{0}).has_value());
        core.drive(Timestamp{10});
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Handshaking);
        EXPECT_FALSE(core.isFinished());
    }

    /**
     * @brief 只交来后半段握手字节时服务端不该有反应，补齐了才产出飞行
     */
    TEST(QuicConnectionCore, BuffersOutOfOrderCryptoBytesUntilTheStreamIsComplete)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        const auto [lateFragment, headFragment] = client.buildReversedCryptoFragments();

        ASSERT_TRUE(core.onDatagramReceived(lateFragment, Timestamp{0}).has_value());
        core.drive(Timestamp{10});
        const std::vector<std::vector<std::uint8_t>> afterTail = drain(core);
        for (const auto &datagram: afterTail)
        {
            client.consume(datagram);
        }
        // 服务端可以（也应该）确认收到了这个包，但绝不能交出任何握手字节：ClientHello 还不完整
        EXPECT_EQ(client.serverCryptoByteCount(QuicEncryptionLevel::Initial), 0U);
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Handshaking);

        ASSERT_TRUE(core.onDatagramReceived(headFragment, Timestamp{1000}).has_value());
        core.drive(Timestamp{1010});
        const std::vector<std::vector<std::uint8_t>> serverDatagrams = drain(core);
        ASSERT_FALSE(serverDatagrams.empty()) << "两段补齐后服务端该产出首批飞行";
        for (const auto &datagram: serverDatagrams)
        {
            client.consume(datagram);
        }
        EXPECT_GT(client.serverCryptoByteCount(QuicEncryptionLevel::Initial), 0U);
    }

    /**
     * @brief 对端参数里的源标识与实际收到的不符，要发 CONNECTION_CLOSE 收口
     */
    TEST(QuicConnectionCore, ClosesWhenPeerSourceConnectionIdDoesNotMatch)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        // 参数里的 ISCID 写成另一个标识：§7.3 的绑定校验必须把它抓出来
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId, true);

        std::vector<std::vector<std::uint8_t>> serverDatagrams;
        for (int round = 0; round < 6 && core.phase() == QuicConnectionPhase::Handshaking; ++round)
        {
            for (const auto &datagram: client.buildFlight())
            {
                ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{0}).has_value());
                core.drive(Timestamp{5});
                serverDatagrams = drain(core);
            }
            client.adoptKeys();
            for (const auto &datagram: serverDatagrams)
            {
                client.consume(datagram);
            }
            client.adoptKeys();
        }

        EXPECT_EQ(core.phase(), QuicConnectionPhase::Closing) << "绑定校验没过却没收口";
        EXPECT_EQ(core.peerTransportParameters(), nullptr) << "不合格的参数不该被交给调用方";
        EXPECT_TRUE(core.isFinished()) << "收口的同时要把 CONNECTION_CLOSE 排进待发队列";
    }

    /**
     * @brief HANDSHAKE_DONE 要等对端确认过 Handshake 包，且只发一次
     */
    TEST(QuicConnectionCore, SendsHandshakeDoneOnceAfterAcknowledgement)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);

        std::vector<std::vector<std::uint8_t>> serverDatagrams;
        // 客户端可能在 consume 里就把手握完了，最后一条飞行要等下一轮 buildFlight 才发出去，
        // 所以循环条件两侧都看：只有双方都到位才算跑完
        for (int round = 0; round < 6 && !(client.isHandshakeCompleted() && core.phase() == QuicConnectionPhase::Established); ++round)
        {
            for (const auto &datagram: client.buildFlight())
            {
                ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{0}).has_value());
                core.drive(Timestamp{5});
                serverDatagrams = drain(core);
            }
            client.adoptKeys();
            for (const auto &datagram: serverDatagrams)
            {
                client.consume(datagram);
            }
            client.adoptKeys();
        }
        ASSERT_TRUE(client.isHandshakeCompleted());
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);

        // 到这一步服务端还没收到任何对本空间的确认，HANDSHAKE_DONE 不该出现
        for (const auto &datagram: serverDatagrams)
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.handshakeDoneFrameCount(), 0U) << "对端还没确认 Handshake 包就发了 HANDSHAKE_DONE";

        client.acknowledgeServerPacket(QuicEncryptionLevel::Handshake, 0);
        ASSERT_TRUE(core.onDatagramReceived(client.lastSentAcknowledgement(), Timestamp{8000}).has_value());
        core.drive(Timestamp{8000});
        const std::vector<std::vector<std::uint8_t>> afterAcknowledgement = drain(core);
        ASSERT_FALSE(afterAcknowledgement.empty()) << "确认之后该有产出（HANDSHAKE_DONE）";
        for (const auto &datagram: afterAcknowledgement)
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.handshakeDoneFrameCount(), 1U);
        // 级别必须是 1-RTT：HANDSHAKE_DONE 在 §19 帧表里 Protection 列只有 1，Figure 5 也把它画在
        // 1-RTT 包里。发到 Handshake 空间里，对端（aioquic 实测）会按 PROTOCOL_VIOLATION 收口
        ASSERT_TRUE(client.handshakeDoneLevel().has_value());
        EXPECT_EQ(*client.handshakeDoneLevel(), QuicEncryptionLevel::Application) << "HANDSHAKE_DONE 是 1-RTT 帧，出现在别的级别会被判 PROTOCOL_VIOLATION";

        // 再推几轮也不该重发：计数器不重置，重发会直接变成 2
        core.drive(Timestamp{9000});
        core.drive(Timestamp{10000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.handshakeDoneFrameCount(), 1U) << "HANDSHAKE_DONE 发过之后不该再发第二次";
    }

    /**
     * @brief 握手包在途丢失后，探测超时期要把仍未确认的握手字节重发出去
     * @details 客户端故意不看服务端的 Handshake 级报文：补齐重发之后握手才继续得下去，
     *          这正是「丢一个包就卡死」那条老路的对照面
     */
    TEST(QuicConnectionCore, RetransmitsDroppedHandshakePacketsOnProbeTimeout)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        client.dropHandshakePackets(true);
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        ASSERT_FALSE(client.isHandshakeCompleted()) << "Handshake 字节被丢光了才该停在这儿";
        ASSERT_EQ(client.serverReceivedPacketCount(QuicEncryptionLevel::Handshake), 0U);

        // Initial 包已被确认，因此有了一个 RTT 样本；Handshake 包全都没收，定时器只能靠探测超时
        const std::optional<Timestamp> deadline = core.nextTimeout();
        ASSERT_HAS_VALUE(deadline) << "仍有未确认的握手包在途，必须武装定时器";
        // 没采到样本时 PTO 约是 999 毫秒（初值 333 + 4×166），采到 9 毫秒的样本后应在 5 万微秒以内
        EXPECT_LT(*deadline, Timestamp{500000}) << "有了 RTT 样本之后 PTO 不该还停在没采过样本的初值上";

        client.dropHandshakePackets(false);
        core.onTimeout(*deadline);
        const std::vector<std::vector<std::uint8_t>> retransmitted = drain(core);
        ASSERT_FALSE(retransmitted.empty()) << "探测超时期该重发仍未确认的握手字节（RFC 9002 §6.2.2）";
        for (const auto &datagram: retransmitted)
        {
            client.consume(datagram);
        }
        ASSERT_TRUE(client.isHandshakeCompleted()) << "重发的那段字节没能让握手继续";

        for (int round = 4; round < 6; ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Established);
        EXPECT_GT(client.serverReceivedPacketCount(QuicEncryptionLevel::Handshake), 0U);
    }

    /**
     * @brief Application 空间被整段黑洞之后判成持久拥塞，拥塞窗口落到最小窗（RFC 9002 §7.6.2 的接线）
     * @details 恢复层与拥塞层各自有用例钉自己的判据，这一格钉的是「核心层把那条信号接到了动作上」。
     *          形状照 §7.6.1 的例子来：Application 的报文在客户端整段收不到（黑洞），服务端只能靠 PTO
     *          不停重发——包号一路涨、发出时刻被退避越拉越开，而这一段里没有任何包被确认。放行之后
     *          那条探针终于收到，客户端拿它回一次确认，最大确认值一次抬过整段 ⇒ 一趟判丢就把这段按包号
     *          阈值全部判丢，最旧与最新被判丢的包相隔越过 3 倍 PTO ⇒ 持久拥塞，窗口按 §7.6.2 落到
     *          2×1200，而不是停在 NewReno 那一档（实测放行前窗口还涨到 14898）。
     *          为什么挑 Application 而不是 Handshake：握手一确认 Handshake 空间就整体退休，那里的在途
     *          既不会被确认也不会被判丢，永远攒不出这段跨度（同一理由见 `RetiresTheInitialSpaceOnce...`）。
     */
    TEST(QuicConnectionCore, RestartsCongestionWindowAfterPersistentCongestion)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get());
        // 这一条测的是「整段没有确认 ⇒ 判死 ⇒ 窗口落到最小窗重启」，把路径 MTU 探针关掉：开着它，
        // 已确认的尺寸就是 1232，出包的条数与每包大小都会挪动段的边界（「段内出现过确认就不判死」
        // 那一格在恢复层有用例按微秒钉住，见 TestQuicRecovery 的 WithholdsPersistentCongestion...）
        configuration.pathMtuProbeAllowed = false;
        QuicConnectionCore core(std::move(configuration));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 一段比一个拥塞窗口短、但够发好几轮的正文：黑洞里服务端总有东西要发，判丢的跨度才攒得起来
        ASSERT_GT(core.streamLayer().writeStreamData(0x00, payloadBytes(std::string(32U * 1024U, 'x')), true), 0U);
        core.drive(Timestamp{50000});

        client.blackholePackets(QuicEncryptionLevel::Application);
        const std::size_t windowBefore = core.congestionWindowByteLength();
        ASSERT_GT(core.bytesInFlightByteCount(), 0U) << "黑洞开始之前在途就该非空，否则这一段没有东西可判丢";

        Timestamp now{60000};
        for (int round = 0; round < 8; ++round)
        {
            exchange(core, client, now);
            const std::optional<Timestamp> deadline = core.nextTimeout();
            ASSERT_HAS_VALUE(deadline) << "第 " << round << " 轮没有定时器，phase=" << static_cast<int>(core.phase()) << " now=" << now.count()
                                       << " inFlight=" << core.bytesInFlightByteCount() << " window=" << core.congestionWindowByteLength();
            now = *deadline;
            core.onTimeout(now);
        }

        // 放行：黑洞之后服务端那条探针终于被收下，紧接着一次确认把最大确认值抬过整段
        client.clearPacketBlackhole();
        exchange(core, client, now + Timestamp{1000});
        const Timestamp releaseTime = now + Timestamp{3000};
        ASSERT_TRUE(core.onDatagramReceived(client.buildRepeatedAcknowledgement(QuicEncryptionLevel::Application), releaseTime).has_value());
        core.drive(releaseTime);

        EXPECT_GT(core.persistentCongestionEventCount(), 0U) << "整段没有确认的判丢没被算成持久拥塞：恢复层或核心层那条接线没通";
        EXPECT_EQ(core.congestionWindowByteLength(), 2U * 1200U) << "判成持久拥塞之后窗口应当落到最小窗（2×数据报上限）";
        EXPECT_LT(core.congestionWindowByteLength(), windowBefore) << "重启前的窗口还比最小窗大，说明上面那格是巧合而不是重启的结果";
    }

    /**
     * @brief 中间空一包时，定时器到点按时间阈值判丢并补发那一段字节
     * @details 与「整级丢弃」那条用例的分工：这条走 RFC 9002 §6.1.2 的时间阈值判丢，
     *          那条走 §6.2.2 的探测超时——两条路的触发者与记账都不一样
     */
    TEST(QuicConnectionCore, RetransmitsHandshakeBytesJudgedLostByTimeThreshold)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        client.skipPacketNumber(QuicEncryptionLevel::Handshake, std::uint64_t{0});

        exchange(core, client, Timestamp{0});
        exchange(core, client, Timestamp{10000});
        ASSERT_FALSE(client.isHandshakeCompleted()) << "第 0 包被跳过，后面的字节只能先堵在乱序缓存里";

        // 最大确认值抬到 1 之后，下面的空洞才有资格被判丢：时刻是发出时刻 1000 加上 9/8×最新 RTT
        const std::optional<Timestamp> deadline = core.nextTimeout();
        ASSERT_HAS_VALUE(deadline) << "有空洞未被确认，必须武装时间阈值定时器";
        EXPECT_EQ(*deadline, Timestamp{11125}) << "判丢时刻应是 1000 + 9/8×9000（§6.1.2）";

        const std::size_t handshakeBytesBefore = client.serverCryptoByteCount(QuicEncryptionLevel::Handshake);
        core.onTimeout(*deadline);
        const std::vector<std::vector<std::uint8_t>> retransmitted = drain(core);
        ASSERT_FALSE(retransmitted.empty()) << "判丢之后该按原偏移补发那一段字节";
        for (const auto &datagram: retransmitted)
        {
            client.consume(datagram);
        }
        EXPECT_GT(client.serverCryptoByteCount(QuicEncryptionLevel::Handshake), handshakeBytesBefore) << "补发的字节没有续上 Handshake 流的空洞";
        finishAfterHandshakeGap(core, client);
    }

    /**
     * @brief 没有新确认的重复 ACK 也要判丢并补发，不必等定时器（RFC 9002 §A.7 第 5 步无条件）
     * @details 只认「有新确认才判丢」会让补发晚一个定时器粒度：这条用例整个跳过定时器
     */
    TEST(QuicConnectionCore, RetransmitsOnRedundantAcknowledgementWithoutWaitingForTimer)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        client.skipPacketNumber(QuicEncryptionLevel::Handshake, std::uint64_t{0});

        exchange(core, client, Timestamp{0});
        exchange(core, client, Timestamp{10000});
        ASSERT_FALSE(client.isHandshakeCompleted());

        const std::size_t handshakeBytesBefore = client.serverCryptoByteCount(QuicEncryptionLevel::Handshake);
        ASSERT_TRUE(core.onDatagramReceived(client.buildRepeatedAcknowledgement(QuicEncryptionLevel::Handshake), Timestamp{30000}).has_value());
        core.drive(Timestamp{30000});
        const std::vector<std::vector<std::uint8_t>> retransmitted = drain(core);
        ASSERT_FALSE(retransmitted.empty()) << "重复的确认里也该判丢并补发，而不是干等定时器";
        for (const auto &datagram: retransmitted)
        {
            client.consume(datagram);
        }
        EXPECT_GT(client.serverCryptoByteCount(QuicEncryptionLevel::Handshake), handshakeBytesBefore) << "补发的字节没有续上 Handshake 流的空洞";
        finishAfterHandshakeGap(core, client);
    }

    /**
     * @brief 两段互不相邻的握手空洞同时判丢时，各自按自己的偏移补发
     * @details 钉的是重发队列「队首被整包带走后出队」这一步的边界：区间必须在出队前就按队首算好，
     *          出队之后再从队首取数拿到的是第二段，补发的会是重复字节，而真正缺的那段被从账上
     *          抹掉、永不重发（RFC 9002 §6.2：判丢的字节按原偏移进新包）。造形要靠长证书链把航班
     *          撑到七包开外，压住 ACK 并用带 PADDING 的 PING 撑反放大额度（§8.1），再跳过 PN2 与 PN4。
     */
    TEST(QuicConnectionCore, RetransmitsBothNonAdjacentCryptoHolesAtTheirOwnOffsets)
    {
        const FixtureContext serverContext = FixtureContext::server("test_chain_cert.pem");
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        client.skipPacketNumbers(QuicEncryptionLevel::Handshake, {2, 4});
        client.suppressAcknowledgements(QuicEncryptionLevel::Handshake);

        exchange(core, client, Timestamp{0});
        // 压住 ACK 期间服务端只有 ClientHello 那 1200 字节的 3 倍额度；五条垫包把额度撑过整条
        // 证书链航班，航班发完之后的纯确认包接着推包号——最大确认值要越过 4+3，两个空洞才都
        // 落在包号阈值之内（§6.1.1），同一次确认处理把它们一起判丢、一起进重发队列
        for (int ping = 0; ping < 5; ++ping)
        {
            feed(core, client.buildPaddedPing(QuicEncryptionLevel::Handshake, 1100), Timestamp{10000 * (ping + 1)});
            // feed 只喂不收：额度每撑开一档，服务端续上的航班都要交回客户端，包号才推得过去
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
        }
        ASSERT_GE(client.serverReceivedPacketCount(QuicEncryptionLevel::Handshake), 7U) << "航班没撑够长，造不出两个都落在包号阈值之内的不相邻空洞";
        ASSERT_FALSE(client.isHandshakeCompleted()) << "还空着两段，握手此时不该完成";

        const std::size_t handshakeBytesBefore = client.serverCryptoByteCount(QuicEncryptionLevel::Handshake);
        ASSERT_TRUE(core.onDatagramReceived(client.buildRepeatedAcknowledgement(QuicEncryptionLevel::Handshake), Timestamp{60000}).has_value());
        Timestamp retransmissionTime{61000};
        if (const std::optional<Timestamp> deadline = core.nextTimeout(); deadline.has_value())
        {
            // 包号阈值若没把第二个空洞一起判掉，让时间阈值的定时器补一拍
            core.onTimeout(*deadline);
            retransmissionTime = *deadline + Timestamp{1000};
        }
        core.drive(retransmissionTime);

        const std::vector<std::vector<std::uint8_t>> retransmitted = drain(core);
        ASSERT_FALSE(retransmitted.empty()) << "两个空洞都判丢了，重发队列不该是空的";
        for (const auto &datagram: retransmitted)
        {
            client.consume(datagram);
        }
        EXPECT_GT(client.serverCryptoByteCount(QuicEncryptionLevel::Handshake), handshakeBytesBefore) << "补发没有推进连续前缀：队首那段多半按错误的区间发了重复字节";
        ASSERT_TRUE(client.isHandshakeCompleted()) << "两段空洞补齐后握手该接上；缺一段就说明重发账把它抹掉了";

        client.skipPacketNumber(QuicEncryptionLevel::Handshake, std::nullopt);
        client.resumeAcknowledgements(QuicEncryptionLevel::Handshake);
        for (int round = 7; round < 10; ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Established);
    }

    /**
     * @brief 没被确认的 HANDSHAKE_DONE 要跟着探针重发，确认之后才收手（§19.20）
     * @details 「一生只发一次」是错的读法：§13.1 明确写它 MUST be retransmitted until acknowledged
     */
    TEST(QuicConnectionCore, RetransmitsHandshakeDoneUntilItIsAcknowledged)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get());
        // 这一条测的是 PTO/空闲那一把钟，关掉路径 MTU 探测：探针到点会发一条带 PING 的报文，
        // 也会占住 nextTimeout()，两件事各自都成立，混进来就分不清是谁的判据在响
        configuration.pathMtuProbeAllowed = false;
        QuicConnectionCore core(std::move(configuration));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);

        // 这里刻意不走 exchange：那条路会把服务端每个包都确认掉，DONE 一出门就「已确认」，
        // 要验的重发也就没得验了。只收不答，它才会一直挂在途上
        for (int round = 0; round < 6 && !(client.isHandshakeCompleted() && core.phase() == QuicConnectionPhase::Established); ++round)
        {
            const Timestamp now{1000 * round};
            for (const auto &datagram: client.buildFlight())
            {
                ASSERT_TRUE(core.onDatagramReceived(datagram, now).has_value());
            }
            core.drive(now + Timestamp{5});
            client.adoptKeys();
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
            client.adoptKeys();
        }
        ASSERT_TRUE(client.isHandshakeCompleted());
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);
        EXPECT_EQ(client.handshakeDoneFrameCount(), 0U) << "对端还没确认过 Handshake 包，DONE 不该出现";

        // §4.1.2：服务端「握手已确认」的判据就是对端确认了 Handshake 空间的包，确认之后 DONE 才出门
        client.acknowledgeServerPacket(QuicEncryptionLevel::Handshake, 0);
        ASSERT_TRUE(core.onDatagramReceived(client.lastSentAcknowledgement(), Timestamp{20000}).has_value());
        core.drive(Timestamp{20005});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        ASSERT_EQ(client.handshakeDoneFrameCount(), 1U) << "确认之后该发出 DONE，且此刻只有一份";

        // 把 Initial 与 Handshake 两个空间确认干净，只留带 DONE 的这一包在途：否则先到期的定时器属于
        // Handshake 空间，那一趟探针补的是握手字节，与 DONE 无关
        for (const auto &datagram: client.buildAcknowledgements(QuicEncryptionLevel::Application))
        {
            ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{30000}).has_value());
        }
        core.drive(Timestamp{30005});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.handshakeDoneFrameCount(), 1U) << "另两个空间的确认不该顺带把 DONE 再发一遍";

        const std::optional<Timestamp> firstDeadline = core.nextTimeout();
        ASSERT_HAS_VALUE(firstDeadline) << "带 DONE 的包没被确认，探测超时应武装起来";
        EXPECT_EQ(client.pingFrameCount(), 0U) << "还在等待窗口里就不该发探针";

        core.onTimeout(*firstDeadline);
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.handshakeDoneFrameCount(), 2U) << "没被确认的 HANDSHAKE_DONE 该跟着探针重发（§19.20）";
        EXPECT_EQ(client.pingFrameCount(), 0U) << "还有可重发的东西时轮不到单发 PING（RFC 9002 §6.2.2）";

        // 全部确认之后就收手：既不再发第三份，也不必为它继续亮着定时器
        for (const auto &datagram: client.buildAcknowledgements())
        {
            ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{40000}).has_value());
        }
        core.drive(Timestamp{40005});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        core.drive(Timestamp{41000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.handshakeDoneFrameCount(), 2U) << "DONE 被确认过之后不该再发（§19.20）";
    }

    /**
     * @brief 在途被全部确认之后定时器该撤掉，不再骚扰对端
     */
    TEST(QuicConnectionCore, ClearsTheProbeOnceEverythingIsAcknowledged)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get());
        // 这一条测的是 PTO/空闲那一把钟，关掉路径 MTU 探测：探针到点会发一条带 PING 的报文，
        // 也会占住 nextTimeout()，两件事各自都成立，混进来就分不清是谁的判据在响
        configuration.pathMtuProbeAllowed = false;
        QuicConnectionCore core(std::move(configuration));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        ASSERT_FALSE(core.nextTimeout().has_value()) << "一个包都没发出去之前不该武装定时器";
        // 头两轮把飞行与 DONE 发完，后两轮是静默往返：客户端把最后收到的包确认掉，服务端才算「全部确认」
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        ASSERT_TRUE(client.isHandshakeCompleted());
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);
        EXPECT_FALSE(core.nextTimeout().has_value()) << "在途清空了还留着定时器，对端会白挨探针";
    }

    /**
     * @brief 重传换了分片大小：与已交字节重叠的那一段剪掉再交给 TLS（RFC 9000 §7.5）
     * @details 两段分片刻意让后一段从头一段的中间开始。不剪的话 TLS 会看到重复字节，握手当场报错
     */
    TEST(QuicConnectionCore, TrimsOverlappingCryptoFragmentsBeforeFeedingTls)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        const auto [head, overlappingTail] = client.buildOverlappingCryptoFragments();
        ASSERT_FALSE(head.empty());
        ASSERT_FALSE(overlappingTail.empty());

        ASSERT_TRUE(core.onDatagramReceived(head, Timestamp{0}).has_value());
        core.drive(Timestamp{1000});
        ASSERT_TRUE(core.onDatagramReceived(overlappingTail, Timestamp{2000}).has_value());
        core.drive(Timestamp{3000});

        const std::vector<std::vector<std::uint8_t>> flight = drain(core);
        EXPECT_NE(core.phase(), QuicConnectionPhase::Closing) << "重叠的那一段没剪掉，TLS 收到了重复字节";
        ASSERT_FALSE(flight.empty()) << "两段合起来才是完整的 ClientHello，服务端该交出它的飞行";
        for (const auto &datagram: flight)
        {
            client.consume(datagram);
        }
        for (int round = 0; round < 6 && !(client.isHandshakeCompleted() && core.phase() == QuicConnectionPhase::Established); ++round)
        {
            exchange(core, client, Timestamp{10000 * (round + 1)});
        }
        EXPECT_TRUE(client.isHandshakeCompleted());
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Established);
    }

    /**
     * @brief 地址验证之前的回量夹在三倍已收字节以内，重发也不能越过这条线（RFC 9000 §8.1）
     * @details 客户端发完 ClientHello 就闭嘴：服务端既没解到 Handshake 报文（地址就没验证过），
     *          又得一次次重发自己的飞行。第二趟重发就已经超出三倍额度，之后每一趟都该被夹住
     */
    TEST(QuicConnectionCore, HoldsEarlyOutputBackAtThreeTimesTheBytesReceived)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        std::size_t        receivedByteCount = 0;
        for (const auto &datagram: client.buildFlight())
        {
            receivedByteCount += datagram.size();
            ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{0}).has_value());
        }
        core.drive(Timestamp{1000});
        std::size_t sentByteCount = 0;
        for (const auto &datagram: drain(core))
        {
            sentByteCount += datagram.size();
            client.consume(datagram);
        }
        ASSERT_GT(sentByteCount, receivedByteCount) << "服务端交出的飞行比收到的是多些，才谈得上夹三倍";
        ASSERT_LE(sentByteCount, 3 * receivedByteCount);

        // 一路探测超时打下去：额度用光之后连探针也发不出去（§8.1 排在 §7.5 的豁免之前）
        for (int attempt = 0; attempt < 6; ++attempt)
        {
            const std::optional<Timestamp> deadline = core.nextTimeout();
            ASSERT_HAS_VALUE(deadline);
            core.onTimeout(*deadline);
            for (const auto &datagram: drain(core))
            {
                sentByteCount += datagram.size();
            }
            EXPECT_LE(sentByteCount, 3 * receivedByteCount) << "第 " << attempt << " 趟重发越过了 §8.1 的三倍额度";
        }
    }

    /**
     * @brief 在途把拥塞窗口占满时，新数据（票据）先被压住；确认把在途销干净之后才放行
     * @details 探针豁免窗口（§7.5），于是一路「重发却没人确认」会把在途抬过初始窗口 12000。
     *          之后握手完成而产生的 NewSessionTicket 是新数据，不豁免，就该等在窗口外面
     */
    TEST(QuicConnectionCore, WithholdsNewCryptoWhileTheCongestionWindowIsFull)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        client.dropHandshakePackets(true);
        exchange(core, client, Timestamp{0});
        exchange(core, client, Timestamp{10000});
        ASSERT_EQ(client.serverReceivedPacketCount(QuicEncryptionLevel::Handshake), 0U) << "Handshake 包都该被丢掉";
        ASSERT_TRUE(core.nextTimeout().has_value());

        // 客户端在 Handshake 空间打一条 PING：服务端解得开它，地址就算验证过了，§8.1 的额度不再卡重发
        ASSERT_TRUE(core.onDatagramReceived(client.buildPing(QuicEncryptionLevel::Handshake), Timestamp{20000}).has_value());
        core.drive(Timestamp{21000});
        drain(core);

        // 十四趟探测超时：Initial 已经确认干净，欠的只剩 Handshake。每趟整段重发约 1.2KB，
        // 累计 16KB 以上，越过慢启动涨到 13200 的拥塞窗口
        Timestamp probeTime{0};
        for (int attempt = 0; attempt < 14; ++attempt)
        {
            const std::optional<Timestamp> deadline = core.nextTimeout();
            ASSERT_HAS_VALUE(deadline);
            probeTime = *deadline;
            core.onTimeout(probeTime);
            ASSERT_FALSE(drain(core).empty()) << "探针豁免拥塞窗口，第 " << attempt << " 趟也该发得出东西（§7.5）";
        }

        // 最后一趟不再丢包：客户端这才拿到服务端的 Finished，但那些探针它一条都没确认
        client.dropHandshakePackets(false);
        const std::optional<Timestamp> deadline = core.nextTimeout();
        ASSERT_HAS_VALUE(deadline);
        probeTime = *deadline;
        core.onTimeout(probeTime);
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        ASSERT_TRUE(client.isHandshakeCompleted()) << "补发的字节该让客户端把握手走完";

        // 只交飞行、不交确认：服务端这时已经在满窗里，新数据该被压住
        for (const auto &datagram: client.buildFlight())
        {
            ASSERT_TRUE(core.onDatagramReceived(datagram, probeTime + Timestamp{1000}).has_value());
        }
        core.drive(probeTime + Timestamp{2000});
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.serverCryptoByteCount(QuicEncryptionLevel::Application), 0U) << "在途已经压满窗口，票据这种新数据不该再往上叠";

        // 把在途确认干净，窗口腾出来，同一批字节就该放行
        exchange(core, client, probeTime + Timestamp{20000});
        EXPECT_GT(client.serverCryptoByteCount(QuicEncryptionLevel::Application), 0U) << "窗口腾出来后，被压住的新数据该跟着下一轮产出";
    }

    /**
     * @brief 解到对端的 Handshake 报文之后，Initial 空间整体退休：不再补发、也不再为它亮定时器
     * @details 客户端一条 Initial 确认都没发出去，服务端的 Initial 在途因此永远清不干净。
     *          空间一退休就该连账一起销（RFC 9001 §4.9.1 + RFC 9002 §A.11）
     */
    TEST(QuicConnectionCore, RetiresTheInitialSpaceOnceThePeerSendsHandshakePackets)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get());
        // 这一条测的是 PTO/空闲那一把钟，关掉路径 MTU 探测：探针到点会发一条带 PING 的报文，
        // 也会占住 nextTimeout()，两件事各自都成立，混进来就分不清是谁的判据在响
        configuration.pathMtuProbeAllowed = false;
        QuicConnectionCore core(std::move(configuration));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        exchange(core, client, Timestamp{0});
        client.suppressAcknowledgements(QuicEncryptionLevel::Initial);
        for (int round = 1; round < 6 && !(client.isHandshakeCompleted() && core.phase() == QuicConnectionPhase::Established); ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        ASSERT_TRUE(client.isHandshakeCompleted()) << "Initial 少一份确认也该握得手——同一批字节在 Handshake 里还有一份";
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);

        const std::size_t initialPackets = client.serverReceivedPacketCount(QuicEncryptionLevel::Initial);
        ASSERT_GT(initialPackets, 1U) << "至少要留下一包没被确认的 Initial，这条用例才不是空转";
        // 再跑两轮静默往返：把 DONE 这些最后一批收到的包确认干净，只剩 Initial 那几包永远悬着
        exchange(core, client, Timestamp{100000});
        exchange(core, client, Timestamp{110000});
        EXPECT_FALSE(core.nextTimeout().has_value()) << "退休了的空间还留着在途账，定时器会一直亮着";
        // 同一笔账在拥塞层也要销掉：退休空间的包既不会被确认也不会被判丢，留着就是永久从可用窗口里
        // 扣走几十 KB（Initial 空间几乎总在握手期退休，这条连接后面一直背着）
        EXPECT_EQ(core.bytesInFlightByteCount(), 0U) << "退休空间的字节没从在途账里销掉，拥塞窗口被永久扣小";
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            const std::optional<Timestamp> deadline = core.nextTimeout();
            if (!deadline.has_value())
            {
                break;
            }
            core.onTimeout(*deadline);
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
        }
        EXPECT_EQ(client.serverReceivedPacketCount(QuicEncryptionLevel::Initial), initialPackets) << "Initial 空间退休后不该再补发它的握手字节";
    }

    /**
     * @brief 空闲到点就静默关闭：不发 CONNECTION_CLOSE，也不留任何待发
     * @details 对端本来就没在说话，收口报文发过去也没人接；本端把状态丢了就完事（RFC 9000 §10.1）
     */
    TEST(QuicConnectionCore, ClosesSilentlyWhenTheConnectionGoesIdle)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get(), kClientConnectionId, 30000);
        // 这一条测的是 PTO/空闲那一把钟，关掉路径 MTU 探测：探针到点会发一条带 PING 的报文，
        // 也会占住 nextTimeout()，两件事各自都成立，混进来就分不清是谁的判据在响
        configuration.pathMtuProbeAllowed = false;
        QuicConnectionCore core(std::move(configuration));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        ASSERT_TRUE(client.isHandshakeCompleted());
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);

        // 用一条明确的 PING 把「最后一次收到包」的时刻钉死，之后只谈 30 秒的额度怎么算
        const Timestamp lastActivity{50000};
        ASSERT_TRUE(core.onDatagramReceived(client.buildPing(QuicEncryptionLevel::Application), lastActivity).has_value());
        core.drive(lastActivity + Timestamp{1000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        const std::optional<Timestamp> deadline = core.nextTimeout();
        ASSERT_HAS_VALUE(deadline) << "宣告了 max_idle_timeout 就该武装空闲定时器";
        // 服务端只回了 ACK：不触发确认的出包不该把计时推后（§10.1 只认「第一个触发确认的包」）
        EXPECT_EQ(*deadline, lastActivity + Timestamp{30000000});

        core.onTimeout(*deadline);
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Closing);
        EXPECT_TRUE(core.isFinished()) << "静默关闭不留收口报文";
        EXPECT_TRUE(drain(core).empty()) << "空闲超时不该发出 CONNECTION_CLOSE（§10.2）";
    }

    /**
     * @brief 有效空闲超时取两端宣告里较小的那一个（§10.1）
     */
    TEST(QuicConnectionCore, UsesTheSmallerIdleTimeoutOfTheTwoPeers)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get(), kClientConnectionId, 30000));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId, false, 10000);
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);

        const Timestamp lastActivity{50000};
        ASSERT_TRUE(core.onDatagramReceived(client.buildPing(QuicEncryptionLevel::Application), lastActivity).has_value());
        core.drive(lastActivity + Timestamp{1000});
        drain(core);

        const std::optional<Timestamp> deadline = core.nextTimeout();
        ASSERT_HAS_VALUE(deadline);
        EXPECT_EQ(*deadline, lastActivity + Timestamp{10000000}) << "对端只宣告 10 秒，本端就不该按 30 秒留着连接";
    }

    /**
     * @brief 钉住：应用忙时的空闲保活只在「快到期」这一段顶一条 PING，而续期仍要以收到过东西为前提
     * @details 需要它的理由：h3 服务端一个处理器的耗时上限是 `writeTimeout`（h1/h2 在处理器相位会把空闲
     *          截止刷成这一段），而 QUIC 的空闲超时只认「有没有报文进来」——一个 40 秒的处理器既不读也不写，
     *          两端各自的 `max_idle_timeout` 先到期，连接被静默收口，同一份业务换到 h3 就丢响应。
     *          RFC 9000 §10.1.2 给的合法解法正是空闲期发一条 PING。
     * @details 另一半判据是不能把它写成无条件续命：续期走 `emitPacket` 里那条既有规则——「收到报文之后的
     *          第一包主动发包才续一期」。对端活着就会回 ACK，那一收把标记清掉、下一轮才还能续；对端没了就
     *          永远收不到报文，截止不再被顶开，连接按原定时刻收口。下面第三条断言钉的就是这一格
     */
    TEST(QuicConnectionCore, KeepalivePingsNearTheIdleDeadlineAndRenewOnlyAfterAReceipt)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get(), kClientConnectionId, 30000));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId, false, 10000);
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);

        constexpr Timestamp kPeriod{10000000}; // 两端宣告里较小的那一个：10 秒
        const Timestamp     lastActivity{50000};
        ASSERT_TRUE(core.onDatagramReceived(client.buildPing(QuicEncryptionLevel::Application), lastActivity).has_value());
        core.drive(lastActivity + Timestamp{1000});
        drain(core);
        const Timestamp originalDeadline = lastActivity + kPeriod;

        // 还早：不该为保活多花一个包（承载层每个节拍都会问一次）
        EXPECT_FALSE(core.requestKeepalive(lastActivity + Timestamp{1000000})) << "离到期还远就发包";
        // 剩不到半期才顶一条探针；同一拍里重复调用不叠加（探针还欠着）
        const Timestamp firstAttempt = lastActivity + Timestamp{6000000};
        EXPECT_TRUE(core.requestKeepalive(firstAttempt));
        EXPECT_FALSE(core.requestKeepalive(firstAttempt)) << "已经欠着一条探针还再排";

        const std::size_t pingCountBefore = client.pingFrameCount();
        core.drive(firstAttempt + Timestamp{1000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.pingFrameCount(), pingCountBefore + 1) << "保活的 PING 没上线：对端的空闲计时顶不住";
        // 节律：一条管四分之一期，刚发过就又发等于每拍一个包
        EXPECT_FALSE(core.requestKeepalive(firstAttempt + Timestamp{99})) << "保活没有节律";
        // 这一包是「收到报文之后的第一个触发确认包」，所以它把截止顶开一期（§10.1 既有判据）
        const Timestamp extendedDeadline = firstAttempt + Timestamp{1000} + kPeriod;
        core.onTimeout(originalDeadline);
        EXPECT_NE(core.phase(), QuicConnectionPhase::Closing) << "保发包没顶开空闲截止：连接还是会在原时刻被掐";

        // 此后对端一句不回：第二次保活可以发包，但不能再把截止往后推——僵尸连接的闸就在这
        const Timestamp secondAttempt = extendedDeadline - Timestamp{4000000};
        EXPECT_TRUE(core.requestKeepalive(secondAttempt));
        core.drive(secondAttempt + Timestamp{1000});
        drain(core);
        core.onTimeout(extendedDeadline);
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Closing) << "没收到过任何报文还在续期：对端消失后这条连接再也收不掉";
    }

    /**
     * @brief 对端宣告一个折不进计时器的 max_idle_timeout 时按「不启用」处置，而不是溢出成乱值
     * @details 变长整数能表达到 2^62-1 毫秒（约 1.46 亿年），而本层的空闲额度是按微秒计的 Timestamp：
     *          毫秒折微秒要乘 1000，天文数字乘完直接越过 int64（有符号溢出，Linux 侧 UBSan 报的就是这一
     *          步）。溢出后的数值带着随机的符号，最坏那一种是「额度跑到过去」——下一次 drive 就把刚建好的
     *          连接判空闲收口，等于对端只发一个传输参数就能按自己的意愿掐断连接。§18.2 里 0 的含义是
     *          「没设这一项」，一个表达不了的巨大值说的也是同一件事，因此两者走同一条出口。
     */
    TEST(QuicConnectionCore, IgnoresAnIdleTimeoutTooLargeToRepresent)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        // 本端不宣告（0），让那个天文数字成为唯一来源，免得「两端取小」先把它挡在闸门外
        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get(), kClientConnectionId);
        // 这一条测的是 PTO/空闲那一把钟，关掉路径 MTU 探测：探针到点会发一条带 PING 的报文，
        // 也会占住 nextTimeout()，两件事各自都成立，混进来就分不清是谁的判据在响
        configuration.pathMtuProbeAllowed = false;
        QuicConnectionCore core(std::move(configuration));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId, false, kQuicMaximumIntegerValue);
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, Timestamp{10000 * round});
        }
        ASSERT_TRUE(client.isHandshakeCompleted());
        ASSERT_EQ(core.phase(), QuicConnectionPhase::Established);

        const Timestamp lastActivity{50000};
        ASSERT_TRUE(core.onDatagramReceived(client.buildPing(QuicEncryptionLevel::Application), lastActivity).has_value());
        core.drive(lastActivity + Timestamp{1000});
        drain(core);

        EXPECT_FALSE(core.nextTimeout().has_value()) << "握手已收清、又不启用空闲超时，这里就不该有任何到期时刻，更不该是一个溢出折出来的乱值";
        // 再往远处驱动一轮：不启用就是永不因空闲收口，这一条把「乱值恰好落在很远的将来」也算进去
        core.drive(lastActivity + Timestamp{2'000'000'000'000'000LL});
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Established) << "对端给的天文数字被折成了一个会到期的空闲定时器";
    }

    /**
     * @brief 一路探测期间不该把自己判空闲：本端发起的触发确认的包也算活动（§10.1）
     * @details 对端一条确认都不发时，「最后一次收到包」的时刻永远不动；只看它的实现会在第 30 秒
     *          把还在努力恢复的连接关掉
     */
    TEST(QuicConnectionCore, KeepsProbingInsteadOfIdlingOut)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get(), kClientConnectionId, 30000));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        client.skipPacketNumber(QuicEncryptionLevel::Application, std::nullopt);
        client.dropHandshakePackets(true);
        exchange(core, client, Timestamp{0});
        exchange(core, client, Timestamp{10000});
        ASSERT_FALSE(client.isHandshakeCompleted()) << "Handshake 包被丢光，握手该停在半路";
        // 一条 Handshake 级的 PING 让服务端确认对端能收发包，§8.1 的额度不再挡住后面的重发
        ASSERT_TRUE(core.onDatagramReceived(client.buildPing(QuicEncryptionLevel::Handshake), Timestamp{20000}).has_value());
        core.drive(Timestamp{21000});
        drain(core);

        // 空闲额度 30 秒，但截止点会因「收包之后第一包主动发的触发确认」再往后推一期（§10.1），
        // 那一刻到底是第几趟探测说不准，所以这里只数探测趟数，收口留给后面那个明确超时的时刻
        int probeRoundCount = 0;
        for (int attempt = 0; attempt < 12; ++attempt)
        {
            const std::optional<Timestamp> deadline = core.nextTimeout();
            ASSERT_HAS_VALUE(deadline);
            // 一旦 nextTimeout 给出的不再是「再探一趟」而是空闲截止点本身，说明探测已经撑满了额度
            core.onTimeout(*deadline);
            if (core.phase() == QuicConnectionPhase::Closing)
            {
                break;
            }
            ASSERT_FALSE(drain(core).empty()) << "第 " << attempt << " 趟探测没东西可发，连接已经死了";
            ++probeRoundCount;
        }
        EXPECT_GE(probeRoundCount, 3) << "退避要能吃满好几趟探测，只撑三趟以下说明 3×PTO 的下限没生效";

        // 到点就静默收口：§10.1 的 idle timeout 是要兑现的承诺，不能被无限退避拖着不关
        core.onTimeout(Timestamp{2000000000});
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Closing);
        EXPECT_TRUE(core.isFinished()) << "空闲超时不该留下收口报文";
        EXPECT_TRUE(drain(core).empty()) << "空闲超时是静默关闭，不发 CONNECTION_CLOSE（§10.2）";
    }

    /**
     * @brief 1-RTT 包里把上层写的流数据带出去，确认之后不再重发
     */
    TEST(QuicConnectionCore, CarriesStreamDataInOneRttPackets)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        const std::string_view          payload = "hello over quic";
        const std::vector<std::uint8_t> written = payloadBytes(payload);
        EXPECT_EQ(core.streamLayer().writeStreamData(0x00, written, true), written.size());
        core.drive(Timestamp{110000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        ASSERT_EQ(client.serverStreamText(), payload);
        ASSERT_FALSE(client.serverStreamRanges().empty());
        EXPECT_EQ(client.serverStreamRanges().front().streamId, 0x00U) << "对端发起的双向流，本端在其上回数据";
        EXPECT_EQ(client.serverStreamRanges().front().beginOffset, 0U);
        EXPECT_EQ(client.serverStreamFinalCount(), 1U);

        // 确认到了，在途账销干净：之后再跑两轮也不该把这些字节再发一遍
        exchange(core, client, Timestamp{120000});
        EXPECT_FALSE(core.streamLayer().hasOutgoingFrames()) << "确认过的数据还挂在待发或重发账上";
        exchange(core, client, Timestamp{130000});
        EXPECT_EQ(client.serverStreamText(), payload) << "确认过了还重发，对端会看到重复字节";
        EXPECT_EQ(client.serverStreamFinalCount(), 1U);
    }

    /**
     * @brief 正文比对端给的额度大：必须先停在窗口上，等对端回窗口之后再按序发完
     * @details 这是大响应在生产里的真实形状（对端的 initial_max_data 与 initial_max_stream_data
     *          都小于正文）。窗口算错的后果不是报错而是对端收到越界字节、或者双方互相等死，
     *          所以要端到端钉住「发出去的字节始终不超过额度、回窗口之后一字节不少地走完」。
     */
    TEST(QuicConnectionCore, HoldsABodyBackUntilThePeerRaisesItsWindow)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        // 对端只给 4096 字节的流级额度，比一个拥塞窗口还小：这样「停在窗口上」这件事只能归功于流量控制
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId, false, 0, 4096);
        finishHandshake(core, client);

        constexpr std::size_t     kBodyByteCount = 128U * 1024U;
        std::vector<std::uint8_t> body(kBodyByteCount);
        for (std::size_t index = 0; index < body.size(); ++index)
        {
            body[index] = static_cast<std::uint8_t>(index % 251U);
        }
        ASSERT_EQ(core.streamLayer().writeStreamData(0x00, body, true), body.size());

        core.drive(Timestamp{110000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_GT(client.serverStreamText().size(), 0U) << "第一轮就该把额度内的字节发出去";
        EXPECT_LE(client.serverStreamText().size(), 4096U) << "对端只给了 4096，一个字节都不许多发（RFC 9000 §4.1）";
        EXPECT_EQ(client.serverStreamFinalCount(), 0U) << "正文没走完就把 FIN 发出去，对端会以为已经收完";
        ASSERT_TRUE(core.streamLayer().hasOutgoingFrames()) << "被窗口挡住时这条流该继续挂在待发账上";

        // 对端边消费边回额度：两档一起往上涨，直到 128 KiB 正文走完
        std::uint64_t raisedTo = 65536U;
        for (int round = 0; round < 40 && client.serverStreamText().size() < body.size(); ++round)
        {
            const Timestamp now{120000 + 10000 * static_cast<std::int64_t>(round)};
            std::string     frames;
            appendQuicFrame(frames, QuicFrame{QuicMaxDataFrame{.maximumData = raisedTo}});
            appendQuicFrame(frames, QuicFrame{QuicMaxStreamDataFrame{.streamId = 0x00, .maximumStreamData = raisedTo}});
            feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), now);
            raisedTo += 65536U;
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
            // 发出去的字节要被确认掉，在途账才会腾出来给下一段，否则窗口一路挂着走不动
            exchange(core, client, now + Timestamp{5000});
        }

        EXPECT_EQ(client.serverStreamText().size(), body.size()) << "回过窗口之后没能把正文发完";
        EXPECT_EQ(client.serverStreamText(), std::string(body.begin(), body.end())) << "到达顺序或字节内容有出入";
        EXPECT_EQ(client.serverStreamFinalCount(), 1U) << "FIN 只该在整个正文之后出现一次";
    }

    /**
     * @brief 探测到期时一条帧都凑不出：退化成单发一条 PING（RFC 9002 §6.2.2）
     * @details 生产里这是「大响应被对端窗口卡住、那批数据又还没被确认」的形状：定时器为在途的包亮着，
     *          可探测到期既不判丢（所以没有重发账）、握手字节也没了、正文又被流量控制挡着。不发 PING
     *          就会一路静默到空闲超时，把还能救的连接判死。
     */
    TEST(QuicConnectionCore, SendsABarePingProbeWhenNothingElseIsSendable)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get());
        // 这一条测的是 PTO/空闲那一把钟，关掉路径 MTU 探测：探针到点会发一条带 PING 的报文，
        // 也会占住 nextTimeout()，两件事各自都成立，混进来就分不清是谁的判据在响
        configuration.pathMtuProbeAllowed = false;
        QuicConnectionCore core(std::move(configuration));
        // 流级额度只有 4096，比一个拥塞窗口小：正文一长必然停在窗口上
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId, false, 0, 4096);
        finishHandshake(core, client);

        std::vector<std::uint8_t> body(128U * 1024U, 0x5a);
        ASSERT_EQ(core.streamLayer().writeStreamData(0x00, body, true), body.size());
        core.drive(Timestamp{110000});
        // 只收不答：那批 STREAM 包永久留在在途账里，定时器正是为它亮起来的
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        const std::size_t creditedByteCount = client.serverStreamText().size();
        ASSERT_GT(creditedByteCount, 0U) << "额度内的字节该先发出去";
        ASSERT_LE(creditedByteCount, 4096U) << "对端只给了 4096";
        ASSERT_EQ(client.pingFrameCount(), 0U) << "还没到期就该安静";

        const std::optional<Timestamp> firstDeadline = core.nextTimeout();
        ASSERT_HAS_VALUE(firstDeadline) << "有包没被确认，探测超时应武装起来";
        core.onTimeout(*firstDeadline);
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.pingFrameCount(), 1U) << "两样可发的都没有时该单发一条 PING（RFC 9002 §6.2.2）";
        EXPECT_EQ(client.serverStreamText().size(), creditedByteCount) << "额度没涨，一个字节都不该多带";

        // PING 自己也是触发确认的包：继续不答就该再探一趟，退避一路涨而不是就此闭嘴
        const std::optional<Timestamp> secondDeadline = core.nextTimeout();
        ASSERT_HAS_VALUE(secondDeadline) << "探针发出去就没下文了，等于自己把连接晾着";
        EXPECT_GT(*secondDeadline, *firstDeadline) << "这一趟该按退避往后推";
        core.onTimeout(*secondDeadline);
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.pingFrameCount(), 2U) << "探针本身没被确认时该继续探（§6.2.2）";

        // 对端确认到位并把额度抬上来：连接从「只发 PING」回到把正文走完
        std::uint64_t raisedTo = 65536U;
        for (int round = 0; round < 40 && client.serverStreamText().size() < body.size(); ++round)
        {
            const Timestamp now{200000 + 10000 * static_cast<std::int64_t>(round)};
            std::string     frames;
            appendQuicFrame(frames, QuicFrame{QuicMaxDataFrame{.maximumData = raisedTo}});
            appendQuicFrame(frames, QuicFrame{QuicMaxStreamDataFrame{.streamId = 0x00, .maximumStreamData = raisedTo}});
            feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), now);
            raisedTo += 65536U;
            exchange(core, client, now + Timestamp{100});
        }
        EXPECT_EQ(client.serverStreamText().size(), body.size()) << "探针续上的连接没把正文发完";
        EXPECT_EQ(client.serverStreamFinalCount(), 1U);
    }

    /**
     * @brief 对端的 STREAM 帧按序交付；上层消费过半之后补一条 MAX_STREAM_DATA
     */
    TEST(QuicConnectionCore, DeliversPeerStreamDataAndRefreshesWindow)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 3000 字节：跨过本端 4096 窗口的「消费一半」那条线，才看得见窗口更新
        const std::vector<std::uint8_t> payload(3000, 'z');
        feed(core, makeStreamDatagram(client, QuicEncryptionLevel::Application, 0x00, 0, payload, true), Timestamp{110000});

        ASSERT_TRUE(core.streamLayer().hasDeliveries());
        const std::optional<QuicStreamDelivery> delivery = core.streamLayer().takeDelivery();
        ASSERT_HAS_VALUE(delivery);
        EXPECT_EQ(delivery->streamId, 0x00U);
        EXPECT_EQ(delivery->bytes, payload);
        EXPECT_TRUE(delivery->isFinal);

        core.streamLayer().releaseReceiveWindow(0x00, payload.size());
        core.drive(Timestamp{111000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        ASSERT_TRUE(client.serverMaxStreamData().has_value()) << "消费掉大半窗口却没补额度，对端很快就会卡死";
        EXPECT_EQ(*client.serverMaxStreamData(), payload.size() + 4096U);
        EXPECT_FALSE(client.serverMaxData().has_value()) << "连接级还剩大半，不该跟着抬";
    }

    /**
     * @brief 带流数据的包被判丢之后按原偏移重发，对端只看到一份字节
     */
    TEST(QuicConnectionCore, RetransmitsStreamDataJudgedLostByTimeThreshold)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 本端只丢第一包：空洞后面还得有被确认的包，前面的那一段才有资格被判丢（§6.1）
        const std::uint64_t droppedPacketNumber = client.serverReceivedPacketCount(QuicEncryptionLevel::Application);
        client.skipPacketNumber(QuicEncryptionLevel::Application, droppedPacketNumber);

        const std::vector<std::uint8_t> payload(3000, 'q');
        EXPECT_EQ(core.streamLayer().writeStreamData(0x00, payload, true), payload.size());
        core.drive(Timestamp{110000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        client.skipPacketNumber(QuicEncryptionLevel::Application, std::nullopt);
        EXPECT_LT(coveredStreamByteCount(client.serverStreamRanges()), payload.size()) << "第一包本该看不见";

        exchange(core, client, Timestamp{120000});
        const std::optional<Timestamp> deadline = core.nextTimeout();
        ASSERT_HAS_VALUE(deadline) << "带数据的包在途，恢复层该亮一个判丢时刻";
        core.onTimeout(*deadline);
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        // 补发只把缺的那一段填回来：总覆盖量正好等于全部字节，偏移 0 也只出现一次
        EXPECT_EQ(coveredStreamByteCount(client.serverStreamRanges()), payload.size()) << "判丢之后没按原偏移补发，或补重了";
        EXPECT_EQ(headRangeCount(client.serverStreamRanges()), 1U);
        EXPECT_EQ(client.serverStreamFinalCount(), 1U) << "FIN 只跟着最后一片，补发不该再带一次";
    }

    /**
     * @brief 越过本端宣告的接收额度：按 FLOW_CONTROL_ERROR 收口
     */
    TEST(QuicConnectionCore, ClosesWhenPeerIgnoresFlowControl)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        const std::vector<std::uint8_t> payload(8, 'x');
        // 本端给这条流的接收上限是 4096，偏移打到 5000 已经越界
        feed(core, makeStreamDatagram(client, QuicEncryptionLevel::Application, 0x00, 5000, payload, false), Timestamp{110000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        EXPECT_TRUE(client.sawConnectionClose()) << "越界的偏移必须通知对端（§10.2）";
        ASSERT_TRUE(client.serverCloseErrorCode().has_value());
        EXPECT_EQ(*client.serverCloseErrorCode(), 0x03U);
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Closing);
    }

    /**
     * @brief 流帧出现在 Initial 包里是 PROTOCOL_VIOLATION（§19.4–§19.14）
     */
    TEST(QuicConnectionCore, RejectsStreamFrameCarriedInInitialPacket)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);

        // 抢在 ClientHello 之前发：再晚一步 Initial 空间就退休了，这条报文连解都解不开
        const std::vector<std::uint8_t> payload = payloadBytes("too early");
        feed(core, makeStreamDatagram(client, QuicEncryptionLevel::Initial, 0x00, 0, payload, false), Timestamp{0});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        EXPECT_TRUE(client.sawConnectionClose());
        ASSERT_TRUE(client.serverCloseErrorCode().has_value());
        EXPECT_EQ(*client.serverCloseErrorCode(), 0x0aU);
    }

    /**
     * @brief 服务端收到 HANDSHAKE_DONE 一律按 PROTOCOL_VIOLATION 收口（§19.20）
     */
    TEST(QuicConnectionCore, RejectsHandshakeDoneSentByPeer)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 帧体就一个变长整数 0x1e：这一帧只有服务端会发，客户端发过来即违规，与本端是否已建立无关
        feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, std::string(1, static_cast<char>(0x1e))), Timestamp{120000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        EXPECT_TRUE(client.sawConnectionClose());
        ASSERT_TRUE(client.serverCloseErrorCode().has_value());
        EXPECT_EQ(*client.serverCloseErrorCode(), 0x0aU);
    }

    /**
     * @brief 客户端发来 NEW_TOKEN：服务端按 PROTOCOL_VIOLATION 收口（RFC 9000 §19.7）
     * @details 这一帧只有服务端会发。旧实现落进默认分支，既不应答也不记账，等于让对端把一条
     *          明令禁止的帧当成正常流量——违规与否必须由本端说出来，而不是靠对端自觉。
     */
    TEST(QuicConnectionCore, RejectsNewTokenSentByTheClient)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 帧体：类型 0x07 + 令牌长度 1 + 一字节令牌
        std::string frames;
        frames.push_back(static_cast<char>(0x07));
        frames.push_back(static_cast<char>(0x01));
        frames.push_back('A');
        feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), Timestamp{120000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        EXPECT_TRUE(client.sawConnectionClose()) << "客户端发来的 NEW_TOKEN 被静默收下了（§19.7 要求 PROTOCOL_VIOLATION）";
        ASSERT_TRUE(client.serverCloseErrorCode().has_value());
        EXPECT_EQ(*client.serverCloseErrorCode(), 0x0aU) << "错误码不是 PROTOCOL_VIOLATION";
        EXPECT_NE(client.serverCloseReasonPhrase().find("NEW_TOKEN"), std::string::npos) << "原因没有点明是哪一帧：" << client.serverCloseReasonPhrase();
    }


    /**
     * @brief 后一段的起点落在已缓存段之内时，必须并进来而不是各留一座孤岛
     * @details 对端重传时换分片大小是合法写法（§19.8 允许任意偏移与长度）：喂完前 3/4 段之后，
     *          剩下的四分之一既不在缓存的键上、也不在期望偏移上——只有合并覆盖区才补得回来
     */
    TEST(QuicConnectionCore, ReassemblesCryptoBytesWhoseRetransmissionUsesDifferentSplits)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        const auto [lateFragment, straddlingFragment] = client.buildStraddlingCryptoFragments();
        ASSERT_FALSE(lateFragment.empty()) << "ClientHello 太短，分不出跨界的两段";

        feed(core, lateFragment, Timestamp{0});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_EQ(client.serverCryptoByteCount(QuicEncryptionLevel::Initial), 0U) << "只到后半段的字节拼不出 ClientHello";

        feed(core, straddlingFragment, Timestamp{2000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_GT(client.serverCryptoByteCount(QuicEncryptionLevel::Initial), 0U) << "跨过缓存段起点的那一段没并进来，握手永远接不上";
    }


    /**
     * @brief 客户端先更新：服务端要用下一代读密钥解开它，并把发密钥推到同一相位后才回确认
     */
    TEST(QuicConnectionCore, UpdatesSendKeysWhenPeerInitiatesKeyUpdate)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        feed(core, client.buildPing(QuicEncryptionLevel::Application), Timestamp{110000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_FALSE(client.sawServerKeyUpdate()) << "对端还没更新，本端不该自己换代";

        client.initiateKeyUpdate();
        feed(core, client.buildPing(QuicEncryptionLevel::Application), Timestamp{120000});
        const std::vector<std::vector<std::uint8_t>> response = drain(core);
        ASSERT_FALSE(response.empty()) << "带新相位的第一包解不开，§6.2 要求的回应就无从谈起";
        for (const auto &datagram: response)
        {
            client.consume(datagram);
        }
        EXPECT_TRUE(client.sawServerKeyUpdate()) << "服务端的确认没用更新后的密钥发（§6.2 要求回确认之前先换）";
        EXPECT_TRUE(client.serverKeyPhase()) << "服务端出包的相位位该跟着翻成 1";
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Established) << "响应一次更新不该把连接弄出问题";
    }

    /**
     * @brief 本端发起更新要等三件事：握手确认、上一相位被确认、3×PTO 静置期满
     */
    TEST(QuicConnectionCore, GatesSelfInitiatedKeyUpdateOnAcknowledgement)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        ASSERT_FALSE(core.canInitiateKeyUpdate(Timestamp{0})) << "握手都没确认，不该允许更新（§6.1）";
        finishHandshake(core, client);

        ASSERT_TRUE(core.canInitiateKeyUpdate(Timestamp{200000})) << "第一次更新没有前序相位要等";
        ASSERT_TRUE(core.initiateKeyUpdate(Timestamp{200000}));
        const auto keyAfterFirstUpdate = core.applicationWriteKeys()->encryptionKey;

        // 更新是靠「下一包用新密钥」 signaled 的，没东西可发时先给点数据它才上得了线
        EXPECT_EQ(core.streamLayer().writeStreamData(0x00, payloadBytes("phase one"), false), 9U);
        core.drive(Timestamp{201000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_TRUE(client.serverKeyPhase()) << "本端发的第一包该带新相位";
        EXPECT_TRUE(client.sawServerKeyUpdate()) << "客户端没跟着换代，两侧相位会一直错开";

        EXPECT_FALSE(core.initiateKeyUpdate(Timestamp{202000})) << "既没确认也没过静置期";
        exchange(core, client, Timestamp{210000});
        // 静置期按 PTO 的倍数算，就按倍数断言：写死时刻会在 RTT 样本一变之后变成巧合
        const Timestamp probePeriod = core.probeTimeoutPeriod();
        EXPECT_FALSE(core.canInitiateKeyUpdate(Timestamp{210000} + probePeriod * 2)) << "两倍 PTO 就放行，太早了（§6.5）";
        ASSERT_TRUE(core.canInitiateKeyUpdate(Timestamp{210000} + probePeriod * 3)) << "满 3×PTO 该放行";
        ASSERT_TRUE(core.initiateKeyUpdate(Timestamp{210000} + probePeriod * 4)) << "两道门禁都过了该放行";
        EXPECT_NE(core.applicationWriteKeys()->encryptionKey, keyAfterFirstUpdate) << "第二次更新没换密钥";
        // 这一回一个包都不发：静置期再久也不该放行，两侧可能还没拿到新密钥（§6.1 的硬条件）
        EXPECT_FALSE(core.canInitiateKeyUpdate(Timestamp{100000000})) << "本相位没有任何包被确认过，不该放行第二次更新";
    }

    /**
     * @brief 相位对不上又拿不到对应代际的密钥：静默丢弃，不收口也不产出
     */
    TEST(QuicConnectionCore, DropsPacketWithUnusableKeyPhase)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 只翻相位位、不换密钥，还把包号压回当前相位之前：这就是「伪造一个密钥更新」的样子。
        // 本端此刻既没有下一代读密钥、也没有上一代，唯一正确的反应是丢掉且什么都不做（§6.5）
        core.drive(Timestamp{109000});
        drain(core);
        ASSERT_TRUE(core.onDatagramReceived(client.buildPingWithFlippedKeyPhase(QuicEncryptionLevel::Application, std::uint64_t{0}), Timestamp{110000}).has_value());
        core.drive(Timestamp{111000});
        EXPECT_TRUE(drain(core).empty()) << "解不开的包不该惊动任何一侧状态";
        EXPECT_EQ(core.phase(), QuicConnectionPhase::Established) << "相位不合不是对端违规，不能收口";
    }

    /**
     * @brief 一条入向报文「进门」要付多少次分配
     * @details 解头部保护要一份整包可写副本、AEAD 解密要一份明文缓冲，这两份都要在判断
     *          「这条报文解不解得开」之前先分配出来，因此是与收没收到正文无关的固定成本。
     *          用重复包号那一支来量：它一定走到「这个包号已收过」就返回，帧解码与流层记账
     *          摊不进读数，剩下的正是进门那两份缓冲。
     */
    TEST(QuicConnectionCore, ReceivePathScratchBuffersAreReusedAcrossDatagrams)
    {
        ASYN_SKIP_IF_ALLOCATION_PROBE_IS_BLIND();
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 正文取满一条 typical MTU：进门那两份缓冲都是按包长分配的，小包会把收益藏起来
        const std::string               bodyText(1100U, 'p');
        const std::vector<std::uint8_t> body     = payloadBytes(bodyText);
        const std::vector<std::uint8_t> datagram = makeStreamDatagram(client, QuicEncryptionLevel::Application, 4ULL, 0ULL, body, false);
        ASSERT_GT(datagram.size(), body.size()) << "这条报文没带上整包开销，读数量的不是被测形状";
        ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{70000}).has_value()) << "第一条就没被收下，稳态无从谈起";

        const auto feedOnce = [&core, &datagram]() -> std::size_t
        {
            static_cast<void>(core.onDatagramReceived(datagram, Timestamp{80000}));
            return datagram.size();
        };

        const AllocationProfile profile = measurePerOperation(feedOnce);
        EXPECT_EQ(profile.resultSum, kMeasurementIterations * datagram.size()) << "有一千次里没走完这段路径，读数不可信";
        std::printf("quic 收一条 %zu 字节的 1-RTT 报文：每次 %llu 次分配 / %llu 字节\n", datagram.size(),
                    static_cast<unsigned long long>(profile.totalAllocations / kMeasurementIterations),
                    static_cast<unsigned long long>(profile.totalBytes / kMeasurementIterations));
        // 进门那两份缓冲按线程复用之后，这一档不该再有任何一次分配
        EXPECT_EQ(profile.totalAllocations, 0ULL) << "收包路径上又出现了逐包分配：读数为每次 " << static_cast<unsigned long long>(profile.totalAllocations / kMeasurementIterations)
                                                  << " 次";
    }

    /**
     * @brief 收一条「新包号」的报文要付多少次分配
     * @details 上面那条量的是重复包号那一支（读到零），真实流量每包都是新包号，还要再付帧解码与
     *          「记进已收包号集合」。包号改成区间记账之后，这一支也应当归零：续接只改尾端那个数，
     *          不再为每个包号申请一个树节点。
     */
    TEST(QuicConnectionCore, FreshPacketNumberAllocationLedger)
    {
        ASYN_SKIP_IF_ALLOCATION_PROBE_IS_BLIND();
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        std::string pingFrames;
        appendQuicFrame(pingFrames, QuicFrame{QuicPingFrame{}});

        // 多备一条：第一条只用来把逐线程的复用缓冲长到位，测量窗口里剩下的才是稳态
        std::vector<std::vector<std::uint8_t>> pool;
        pool.reserve(kMeasurementIterations + 1U);
        std::size_t poolByteCount = 0;
        for (std::uint64_t index = 0; index <= kMeasurementIterations; ++index)
        {
            pool.push_back(client.buildDatagramWith(QuicEncryptionLevel::Application, pingFrames));
            poolByteCount += pool.back().size();
        }
        ASSERT_EQ(pool.size(), kMeasurementIterations + 1U);
        ASSERT_TRUE(core.onDatagramReceived(pool.front(), Timestamp{190000}).has_value()) << "热身那一条就没被收下，稳态无从谈起";
        // 窗口跑的是热身之后的那一千条，标记之和要跟着扣掉热身那条的字节数
        const std::size_t windowByteCount = poolByteCount - pool.front().size();

        std::size_t poolIndex = 1U;
        const auto  feedFresh = [&core, &pool, &poolIndex, &windowByteCount]() -> std::size_t
        {
            const std::vector<std::uint8_t> &datagram = pool[poolIndex];
            poolIndex                                 = poolIndex + 1U < pool.size() ? poolIndex + 1U : 1U;
            // 只有解密成功才算数：包号重复或密钥不合都会返回空，读数就会对不上而不是假绿
            return core.onDatagramReceived(datagram, Timestamp{200000 + poolIndex * 10}).has_value() ? datagram.size() : 0U;
        };

        AsynGyanis::TestSupport::resetAllocationHistogram();
        const AllocationProfile profile = measurePerOperation(feedFresh);
        EXPECT_EQ(profile.resultSum, windowByteCount) << "有一千包没被真正解开并收下，读数不可信";
        std::printf("quic 收一条新包号的 PING 报文：每次 %llu 次分配 / %llu 字节\n", static_cast<unsigned long long>(profile.totalAllocations / kMeasurementIterations),
                    static_cast<unsigned long long>(profile.totalBytes / kMeasurementIterations));
        const AsynGyanis::TestSupport::AllocationHistogram histogram = AsynGyanis::TestSupport::snapshotAllocationHistogram();
        for (std::size_t bucket = 0; bucket < histogram.size(); ++bucket)
        {
            if (histogram[bucket] != 0)
            {
                // 打原值而不是摊平值：窗口里混进的首次长容是一笔，摊到一千次就成了「0 次」这种误导读数
                std::printf("  桶 %zu-%zu 字节：一千包合计 %llu 次\n", bucket * 16U, bucket * 16U + 15U, static_cast<unsigned long long>(histogram[bucket]));
            }
        }
        EXPECT_EQ(profile.totalAllocations, 0ULL) << "新包号那一支的逐包分配超过阈值：读数为每次 "
                                                  << static_cast<unsigned long long>(profile.totalAllocations / kMeasurementIterations) << " 次";
    }

    /**
     * @brief 一条确认都没回来之前，核心产的每条数据报都标着 ECT(0)（RFC 9000 §13.4.2 的「先标再验」）
     * @details 恢复层与套接字层各自有用例钉自己那一格，这一格钉的是「核心把恢复层的读数接到了出包通道上」：
     *          这条接线没通的话表现是所有下层用例照样全绿，而线上一个标记都没有——ECN 整件等于没做。
     *          时刻停在第一轮：这时还没有任何确认进来，状态必须还挂在 Testing。
     */
    TEST(QuicConnectionCore, MarksOutgoingDatagramsBeforeTheEcnVerdictIsOpen)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);

        for (const auto &datagram: client.buildFlight())
        {
            ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{0}).has_value());
        }
        core.drive(Timestamp{1000});

        const std::vector<QuicOutboundDatagram> outbound = drainMarked(core);
        ASSERT_FALSE(outbound.empty()) << "收到 ClientHello 就该产出 ServerHello 那一批";
        EXPECT_EQ(core.ecnState(), QuicEcnState::Testing) << "一条确认都还没收到，验证不该已经出结论";
        for (const auto &datagram: outbound)
        {
            EXPECT_EQ(datagram.ecnCodepoint, Platform::kEcnCodepointEctZero) << "试探期每条出包都要带标：本端一停标，这条路就永远验不出来";
        }
    }

    /**
     * @brief 平台不能按单条报文设 ECN 字段时，本端一上来就不标，状态直接落在 Failed（Windows 那一臂的真实形状）
     * @details 这条钉的是外壳带进来的那个平台事实。少了它，本端会在发包凭据里记着「带标」而线上一个字节
     *          都没标：§13.4.2.1 的增量校验于是拿本端这份错账把一条好路判成验证失败，读数上看不出
     *          原因是平台而不是路。判据取两处——出包那一格是 NotCapable，且状态一进核心就是 Failed，
     *          不是等对端把计数报回来才发现。
     */
    TEST(QuicConnectionCore, KeepsEcnDisabledWhenThePlatformCannotMarkDatagrams)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get());
        configuration.supportsPerDatagramEcnField     = false;
        QuicConnectionCore core(std::move(configuration));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);

        EXPECT_EQ(core.ecnState(), QuicEcnState::Failed) << "平台标不了就该一上来落在 Failed，别等对端的计数来揭穿本端";

        for (const auto &datagram: client.buildFlight())
        {
            ASSERT_TRUE(core.onDatagramReceived(datagram, Timestamp{0}).has_value());
        }
        core.drive(Timestamp{1000});
        const std::vector<QuicOutboundDatagram> outbound = drainMarked(core);
        ASSERT_FALSE(outbound.empty()) << "这一条只是要拿到出包，没产出就无法判那一格";
        for (const auto &datagram: outbound)
        {
            EXPECT_EQ(datagram.ecnCodepoint, Platform::kEcnCodepointNotCapable) << "本平台设不了那一格，本端就不该在账上假装标过";
        }
    }

    /**
     * @brief 收到的报文按 ECN 字段分格计数并在确认帧里原样报出去；读不到字段的平台一条都不报（§13.4.1、§19.3.2）
     * @details 三臂同用一台状态机，按「先不给字段、再给字段、最后重发一条重复的」的顺序走：
     *          ①本端从没读到过 ECN 字段时，ACK 必须是 0x02 而不是报一份全 0——报全 0 会让对端把一条好路
     *          判成不支持 ECN（§13.4.1 明确允许读不到的端点不报）；
     *          ②按 ECT(0)、ECT(0)、ECT(1)、CE 各喂一条，ACK 就该报 {2, 1, 1}；
     *          ③把其中一条重复喂一遍再补一条新的，计数只许涨那一条新的（§13.4.1 末句：重复包不重复计）。
     *          为什么挑 Application 空间：计数按空间各一份（§19.3.2），而握手空间在握手一确认就整体退休，
     *          那一侧的 ACK 再也不会发出来。
     */
    TEST(QuicConnectionCore, ReportsReceivedEcnCountsInItsAcknowledgements)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        Timestamp now{70000};
        // ①这一轮之前从没交过 ECN 字段：本端读不到，就该回一条不带计数的 ACK
        const std::vector<std::uint8_t> blindPing = client.buildPing(QuicEncryptionLevel::Application);
        ASSERT_TRUE(core.onDatagramReceived(blindPing, now).has_value());
        core.drive(now + Timestamp{1000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        EXPECT_FALSE(client.serverReportedEcnCounts(QuicEncryptionLevel::Application).has_value()) << "读不到 ECN 字段却报一份全 0，对端会把好路判死（§13.4.1）";
        EXPECT_EQ(core.receivedEcnCount(QuicEncryptionLevel::Application), (std::array<std::uint64_t, 3>{0, 0, 0})) << "没读到字段就不该有计数";

        // ②四条各带一格标记：ECT(0) 两条、ECT(1) 一条、CE 一条
        std::vector<std::vector<std::uint8_t>> markedPings;
        markedPings.reserve(4);
        for (int index = 0; index < 4; ++index)
        {
            markedPings.push_back(client.buildPing(QuicEncryptionLevel::Application));
        }
        const std::array<std::uint8_t, 4> codepoints{Platform::kEcnCodepointEctZero, Platform::kEcnCodepointEctZero, Platform::kEcnCodepointEctOne, Platform::kEcnCodepointCe};
        for (std::size_t index = 0; index < markedPings.size(); ++index)
        {
            now += Timestamp{10};
            ASSERT_TRUE(core.onDatagramReceived(markedPings[index], now, codepoints[index]).has_value()) << "第 " << index + 1 << " 条带标记的 PING 没被收下";
        }

        // ③把第二条原样再喂一次（同一个包号），另加一条新的 ECT(0)：计数只许涨新那条
        const std::vector<std::uint8_t> laterPing = client.buildPing(QuicEncryptionLevel::Application);
        now += Timestamp{10};
        ASSERT_TRUE(core.onDatagramReceived(markedPings[1], now, Platform::kEcnCodepointEctZero).has_value()) << "重复包应当被正常收下，只是不重复计数";
        now += Timestamp{10};
        ASSERT_TRUE(core.onDatagramReceived(laterPing, now, Platform::kEcnCodepointEctZero).has_value());
        core.drive(now + Timestamp{1000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }

        EXPECT_EQ(core.receivedEcnCount(QuicEncryptionLevel::Application), (std::array<std::uint64_t, 3>{3, 1, 1})) << "ECT(0) 该是 3 条（重复那条不重复计）、ECT(1) 1 条、CE 1 条";
        const std::optional<std::array<std::uint64_t, 3>> reported = client.serverReportedEcnCounts(QuicEncryptionLevel::Application);
        ASSERT_HAS_VALUE(reported) << "本端读得到字段了，ACK 就该带三个计数（帧类型 0x03，§19.3.2）";
        EXPECT_EQ(*reported, (std::array<std::uint64_t, 3>{3, 1, 1})) << "ACK 报的数与核心自己收到的计数不是同一份，对端的校验就会拿假账去比";
    }

    /**
     * @brief 对端报的 CE 计数一涨就把窗口减半，不必等到判丢（RFC 9002 §7.1 的接线）
     * @details 恢复层与拥塞层各钉各的判据，这一格钉的是核心那条线：CE 从「对端的 ACK」走到「本端窗口减半」。
     *          两臂合在同一台状态机上：前一轮对端只报 ECT(0) 不报 CE，窗口只许涨不许降（少了这组对照，
     *          那句「减半」可能只是别的原因造成的）；接着把「网络」的取值换成 CE，走两轮——ACK 滞后一轮，
     *          本端这轮发的包要到下一轮才被确认——之后窗口必须落到大约一半，且状态还是 Capable：
     *          CE 是拥塞信号，不是验证失败。
     */
    TEST(QuicConnectionCore, HalvesCongestionWindowWhenThePeerReportsCongestionExperienced)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        // 握手期间就按 ECT(0) 计并报计数：不然 §13.4.2.1 第一条会把「带标的包被一帧不带计数的确认收走」
        // 判成验证失败，后面根本没有 Capable 这一格可言
        client.setIncomingEcnCodepoint(Platform::kEcnCodepointEctZero);
        finishHandshake(core, client);
        ASSERT_EQ(core.ecnState(), QuicEcnState::Capable) << "对端报的计数对得上、且有带标的包被确认，就该转入 Capable";

        // 一段比一个拥塞窗口长得多的正文：切换标记之后服务端还得连着发好几轮，那些包才够被按 CE 计。
        // 窗口在慢启动里每往返翻一倍，而 CE 计数比数据晚两轮才到，所以正文必须够发到那之后
        ASSERT_GT(core.streamLayer().writeStreamData(0x00, payloadBytes(std::string(512U * 1024U, 'x')), true), 0U);
        exchange(core, client, Timestamp{80000});
        const std::size_t windowBefore = core.congestionWindowByteLength();
        ASSERT_GT(windowBefore, 4U * 1200U) << "窗口还贴着最小窗的话减半这件事看不出来，实读 " << windowBefore;

        exchange(core, client, Timestamp{90000});
        EXPECT_GE(core.congestionWindowByteLength(), windowBefore) << "对端只报 ECT(0)、一条 CE 都没报，本端不该降窗";

        // 路由器开始染色：本端发出的包被按 CE 收下，而它们在恢复层里仍记着发出时的 ECT(0)。
        // 判据按逐轮的形状：CE 计数一到，那一轮必然把窗口压下去——同一帧里被确认的包都发在
        // 这次拥塞事件之前，按 §7.3.2 一条都不涨窗。写成「几轮之后比 windowBefore 小」就等于把
        // 「窗口这几轮涨了多少」编进判据，涨得快的那版实现反而会被判红
        client.setIncomingEcnCodepoint(Platform::kEcnCodepointCe);
        std::size_t windowAfterEachRound = core.congestionWindowByteLength();
        bool        decreasedInSomeRound = false;
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, Timestamp{100000 + round * 10000});
            const std::size_t windowNow = core.congestionWindowByteLength();
            decreasedInSomeRound        = decreasedInSomeRound || windowNow < windowAfterEachRound;
            windowAfterEachRound        = windowNow;
        }
        EXPECT_TRUE(decreasedInSomeRound) << "CE 计数已经报到本端，窗口却一轮都没降过：§7.1 那条比丢包更早的拥塞信号没接到动作上";
        EXPECT_GT(core.congestionWindowByteLength(), 4U * 1200U) << "CE 只该减半，不该跌到最小窗——那是 §7.6.2 持久拥塞的处置，这里是两回事";
        EXPECT_EQ(core.ecnState(), QuicEcnState::Capable) << "CE 是拥塞信号，不该把 ECN 验证判失败";
    }

    TEST(QuicConnectionCore, ProbesALargerDatagramOnceTheHandshakeIsDone)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        // 握手完成的那一轮就把探针发了出去，`exchange` 里对端照例确认上一轮的包——被确认之后这一格
        // 才升为本端尺寸（§14.4：只有被确认的尺寸才算 PLPMTU）
        EXPECT_EQ(core.maximumDatagramPayloadByteLength(), 1232U);
        EXPECT_EQ(core.pathMtuPhase(), QuicPathMtuPhase::Searching);

        ASSERT_GT(core.streamLayer().writeStreamData(0x00, payloadBytes(std::string(8U * 1024U, 'x')), true), 0U);
        core.drive(kPastProbeTimer);
        // 阶梯的下一格 1452 = 以太网 1500 按 IPv6 扣头；正文那几包仍按已确认的 1232 切
        EXPECT_EQ(largestDatagramByteLength(drainMarked(core)), 1452U);
        const auto [probedSize, failedCount] = core.pathMtuProbeState();
        EXPECT_EQ(probedSize, 1452U) << "待探的尺寸要等它被确认才往上推（RFC 8899 §5.3.1：确认之后才改 PLPMTU 与 PROBED_SIZE）";
        EXPECT_EQ(failedCount, 0U);
    }

    TEST(QuicConnectionCore, KeepsTheBasePayloadWhenTheSocketCannotSetDontFragment)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get());
        configuration.pathMtuProbeAllowed             = false; // 套接字设不上 DF：探测的证据链不成立（RFC 9000 §14 的 MUST）
        QuicConnectionCore core(std::move(configuration));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        EXPECT_EQ(core.pathMtuPhase(), QuicPathMtuPhase::Disabled);
        EXPECT_EQ(core.maximumDatagramPayloadByteLength(), 1200U);

        ASSERT_GT(core.streamLayer().writeStreamData(0x00, payloadBytes(std::string(8U * 1024U, 'x')), true), 0U);
        core.drive(kPastProbeTimer);
        // 跨过 PROBE_TIMER 也没有超尺寸的报文：DF 没设上就不探，正文一律按 BASE 那一格切
        EXPECT_LE(largestDatagramByteLength(drainMarked(core)), 1200U);
        EXPECT_EQ(core.pathMtuPhase(), QuicPathMtuPhase::Disabled);
    }

    /**
     * @brief 钉住：核心构造按配置选拥塞算法——缺省 NewReno、显式选 Cubic 就真的走 CUBIC
     * @details 选择点在构造期（此后连接上每个窗口动作都走选定那家），因此不需要任何报文就能钉：
     *          造出核心读它的 `congestionAlgorithm()`，取型对不上就是没接上
     */
    TEST(QuicConnectionCore, HonorsTheConfiguredCongestionAlgorithm)
    {
        const FixtureContext serverContext = FixtureContext::server();
        ASSERT_NE(serverContext.get(), nullptr) << "夹具证书加载失败";

        QuicConnectionCoreConfiguration cubicConfiguration = makeServerConfiguration(*serverContext.get());
        cubicConfiguration.congestionAlgorithm             = QuicCongestionAlgorithmKind::Cubic;
        QuicConnectionCore cubicCore(std::move(cubicConfiguration));
        EXPECT_NE(dynamic_cast<const QuicCubicCongestion *>(&cubicCore.congestionAlgorithm()), nullptr) << "选了 Cubic 就必须真的造出 CUBIC";
        EXPECT_EQ(cubicCore.congestionWindowByteLength(), 12000U) << "初始窗与另一家同值（min(10×1200, max(2×1200, 14720))）";

        QuicConnectionCore defaultCore(makeServerConfiguration(*serverContext.get()));
        EXPECT_NE(dynamic_cast<const QuicCongestionControl *>(&defaultCore.congestionAlgorithm()), nullptr) << "缺省必须保持 NewReno（与这一格落地之前的部署逐字一致）";
    }

    /**
     * @brief 握完手就补一条没在用的标识，并且只在 1-RTT 里发（RFC 9000 §5.1.1、§19 表 3）
     * @details 这一格是「通告了 active_connection_id_limit = 2 却只给一条」的直接反面：本端必须真的
     *          把第二条标识发出去，对端才可能换一条来迁移（§9.5 不许拿同一条标识打两个目的地址）。
     *          判据两面：① 对端那条替身真的收到了 NEW_CONNECTION_ID（序列号 1、长度与握手那条一致、
     *          内容不同）；② 在册条数是 2。发在哪个空间由替身的 1-RTT 守卫看着
     */
    TEST(QuicConnectionCore, AdvertisesASpareConnectionIdOnceOneRttIsReady)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        // 补位与广告可能就发生在握手最后那一轮 drive（应用空间的写密钥在那一轮才武装），因此这里
        // 只看形状不看早晚：至多一条、序列号 1、长度与握手那条一致、内容不同
        ASSERT_LE(client.serverNewConnectionIds().size(), 1U) << "同一轮里重复广告：一条标识发了两遍 NEW_CONNECTION_ID";

        exchange(core, client, Timestamp{120000});
        ASSERT_EQ(client.serverNewConnectionIds().size(), 1U) << "1-RTT 就绪后没补第二条标识：对端的池子只有一个，迁移被锁死";
        EXPECT_EQ(client.serverNewConnectionIds().front().first, 1U) << "新标识的序列号该从 1 起（握手那条是 0）";
        EXPECT_EQ(client.serverNewConnectionIds().front().second.size(), kServerConnectionId.size()) << "长度必须与握手那条一致：短头按定长切标识";
        EXPECT_NE(client.serverNewConnectionIds().front().second, kServerConnectionId) << "补的那条与握手那条相同＝等于没补";
        EXPECT_EQ(core.issuedConnectionIdCount(), 2U) << "对端通告的上限是 2，本端正好签 2 条";

        // 上限到了就不再签：再走一轮也不该多出第三条
        exchange(core, client, Timestamp{121000});
        EXPECT_EQ(client.serverNewConnectionIds().size(), 1U) << "同一批里重复广告；或者超发了：对端只会按上限算，多出来的那条是无效承诺";
        EXPECT_EQ(core.issuedConnectionIdCount(), 2U);
    }

    /**
     * @brief 对端退一条本端签发的标识：立刻从在册表掉出去，并补一条新的（§5.1.1 的 SHOULD）
     * @details 判据三面：① 序列号越界（从没签发过的号）按 §19.16 判 PROTOCOL_VIOLATION 收口；
     *          ② 退一条真签发过的，在册条数不变（退一条补一条）、补出来的那条序列号继续 +1 且内容不同；
     *          ③ 退一条已经退过的（重发导致的重复帧）不报错
     */
    TEST(QuicConnectionCore, ReplacesARetiredConnectionIdAndRefusesUnknownSequences)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        // ③ 先单独验「退一个从没签发过的序列号」：越界即收口，错误码是 PROTOCOL_VIOLATION
        {
            QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
            InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
            finishHandshake(core, client);
            std::string frames;
            appendQuicFrame(frames, QuicFrame{QuicRetireConnectionIdFrame{.sequenceNumber = 7}});
            feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), Timestamp{120000});
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
            ASSERT_TRUE(client.serverCloseErrorCode().has_value()) << "退一个本端从没签发的序列号却没回话";
            EXPECT_EQ(*client.serverCloseErrorCode(), 0x0AU) << "该按 PROTOCOL_VIOLATION 收口（§19.16）";
        }

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{120000});
        ASSERT_EQ(client.serverNewConnectionIds().size(), 1U) << "前置没成立：第二条标识没发出去";

        const std::uint64_t             spareSequence = client.serverNewConnectionIds().front().first;
        const std::vector<std::uint8_t> spareId       = client.serverNewConnectionIds().front().second;

        // ② 退掉它：在册条数不变（退一条补一条），补出来的序列号 +1 且是另一条标识
        std::string retireFrames;
        appendQuicFrame(retireFrames, QuicFrame{QuicRetireConnectionIdFrame{.sequenceNumber = spareSequence}});
        feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, retireFrames), Timestamp{121000});
        EXPECT_EQ(core.issuedConnectionIdCount(), 2U) << "退了一条却没补位：对端手上的池子会越用越空";
        exchange(core, client, Timestamp{122000});
        ASSERT_EQ(client.serverNewConnectionIds().size(), 2U) << "补位没上线";
        EXPECT_EQ(client.serverNewConnectionIds().back().first, spareSequence + 1U) << "序列号必须逐条 +1（§5.1.1）";
        EXPECT_NE(client.serverNewConnectionIds().back().second, spareId) << "补位与刚退掉的那条相同：等于把一条要退休的标识又发了一遍";

        // ③ 重复退同一条（重发导致的重复帧）：幂等，不报错、不再补位
        const std::size_t onlineBefore = client.serverNewConnectionIds().size();
        feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, retireFrames), Timestamp{123000});
        EXPECT_FALSE(client.serverCloseErrorCode().has_value()) << "退一条已经退过的标识报了错：重复帧是常态（§13.3）";
        EXPECT_EQ(core.issuedConnectionIdCount(), 2U);
        exchange(core, client, Timestamp{124000});
        EXPECT_EQ(client.serverNewConnectionIds().size(), onlineBefore) << "重复退一次又补了一条：池子被撑到超过对端上限";
    }

    /**
     * @brief 对端给的标识本端照收、按上限卡住；同号异标识、RPT 大于序列号两类坏帧各有自己的错误码
     * @details 四条判据各自钉一种形状：① 正常收一条 → 持有条数涨到 2；② 再来第三条 → 超过本端通告的
     *          `active_connection_id_limit` → CONNECTION_ID_LIMIT_ERROR（§5.1.1 的 MUST）；③ 换个标识
     *          报同一个序列号 → PROTOCOL_VIOLATION（§19.15 的 MAY，本端从严）；④ RPT 大于序列号 →
     *          FRAME_ENCODING_ERROR（§19.15 的 MUST）
     */
    TEST(QuicConnectionCore, TracksPeerConnectionIdsAndEnforcesItsOwnLimit)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        const auto newConnectionIdDatagram =
                [&](QuicConnectionCore &core, InMemoryQuicClient &client, const std::uint64_t sequence, const std::uint64_t retirePriorTo, const std::vector<std::uint8_t> &id)
        {
            std::string              frames;
            QuicNewConnectionIdFrame frame;
            frame.sequenceNumber      = sequence;
            frame.retirePriorTo       = retirePriorTo;
            frame.connectionId        = id;
            frame.statelessResetToken = std::span<const std::uint8_t>(kPlaceholderResetToken); // 16 字节占位令牌：本端只存不核（§10.3 那一半还没做）
            appendQuicFrame(frames, QuicFrame{frame});
            feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), Timestamp{120000});
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
        };

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        EXPECT_EQ(core.peerConnectionIdCount(), 1U) << "握手那条（对端自报的源标识）该算序列号 0";

        const std::vector<std::uint8_t> firstPeerId(18U, 0x11U);
        newConnectionIdDatagram(core, client, 1, 0, firstPeerId);
        EXPECT_EQ(core.peerConnectionIdCount(), 2U) << "对端给的第二条标识没收下";
        EXPECT_FALSE(client.serverCloseErrorCode().has_value()) << "正常的一条 NEW_CONNECTION_ID 不该让本端收口";

        // 重复收同一条帧：§19.15 明写不算错
        newConnectionIdDatagram(core, client, 1, 0, firstPeerId);
        EXPECT_FALSE(client.serverCloseErrorCode().has_value()) << "同一条帧收两遍被当成错误：重发是常态";
        EXPECT_EQ(core.peerConnectionIdCount(), 2U);

        // 同号异标识 → PROTOCOL_VIOLATION
        newConnectionIdDatagram(core, client, 1, 0, std::vector<std::uint8_t>(18U, 0x22U));
        ASSERT_TRUE(client.serverCloseErrorCode().has_value()) << "同一个序列号报另一条标识却被收下了";
        EXPECT_EQ(*client.serverCloseErrorCode(), 0x0AU);

        // RPT 大于序列号 → FRAME_ENCODING_ERROR
        {
            QuicConnectionCore rptCore(makeServerConfiguration(*serverContext.get()));
            InMemoryQuicClient rptClient(*clientContext.get(), kClientConnectionId);
            finishHandshake(rptCore, rptClient);
            newConnectionIdDatagram(rptCore, rptClient, 1, 2, std::vector<std::uint8_t>(18U, 0x33U));
            ASSERT_TRUE(rptClient.serverCloseErrorCode().has_value()) << "Retire Prior To 大于序列号却被收下了";
            EXPECT_EQ(*rptClient.serverCloseErrorCode(), 0x07U) << "该按 FRAME_ENCODING_ERROR 收口（§19.15）";
        }

        // 第三条：超过本端通告的 active_connection_id_limit=2 → CONNECTION_ID_LIMIT_ERROR
        {
            QuicConnectionCore limitCore(makeServerConfiguration(*serverContext.get()));
            InMemoryQuicClient limitClient(*clientContext.get(), kClientConnectionId);
            finishHandshake(limitCore, limitClient);
            newConnectionIdDatagram(limitCore, limitClient, 1, 0, std::vector<std::uint8_t>(18U, 0x44U));
            EXPECT_FALSE(limitClient.serverCloseErrorCode().has_value());
            newConnectionIdDatagram(limitCore, limitClient, 2, 0, std::vector<std::uint8_t>(18U, 0x55U));
            ASSERT_TRUE(limitClient.serverCloseErrorCode().has_value()) << "第三条标识（共 3 条）超过了本端通告的 2 条却被收下";
            EXPECT_EQ(*limitClient.serverCloseErrorCode(), 0x09U) << "该按 CONNECTION_ID_LIMIT_ERROR 收口（§5.1.1）";
        }
    }

    /**
     * @brief Retire Prior To 递增时：先退后添、退回的每条都发 RETIRE_CONNECTION_ID、在用的那条被退就换一条
     * @details §5.1.2 的「先退再添」顺序是这一格的全部要点——对端（或一份中间设备）用一个更大的 RPT
     *          把自己此前给的标识一次性收回去，本端要按序办：退掉序列号小于 RPT 的那些（各发一条
     *          RETIRE_CONNECTION_ID，且不许不打招呼就忘掉），再把新的那条加进来。握手那条是客户端自报的
     *          源标识、也是本端回包打的那条，它被退之后本端必须换到剩下最小序列号的那条上，否则回包
     *          会继续打在一条已经作废的标识上
     */
    TEST(QuicConnectionCore, RetiresPeerConnectionIdsBeforeAddingTheNewOne)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        ASSERT_EQ(core.activePeerConnectionId().size(), kClientConnectionId.size());

        // 对端先给一条（序列号 1），再用 RPT=2 把 0 与 1 都收回去，同时给出序列号 2 的那条
        const auto advertise = [&](const std::uint64_t sequence, const std::uint64_t retirePriorTo, const std::vector<std::uint8_t> &id)
        {
            std::string              frames;
            QuicNewConnectionIdFrame frame;
            frame.sequenceNumber      = sequence;
            frame.retirePriorTo       = retirePriorTo;
            frame.connectionId        = id;
            frame.statelessResetToken = std::span<const std::uint8_t>(kPlaceholderResetToken);
            appendQuicFrame(frames, QuicFrame{frame});
            feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), Timestamp{120000});
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
        };
        // 长度跟客户端自报的那条一致：短头没有长度字段，对端（包括这份替身）按自己标识的长度切 DCID，
        // 换了长度它就解不开本端打过去的包
        const std::vector<std::uint8_t> secondId(kClientConnectionId.size(), 0x66U);
        advertise(1, 0, secondId);
        ASSERT_EQ(core.peerConnectionIdCount(), 2U);

        const std::vector<std::uint8_t> thirdId(kClientConnectionId.size(), 0x77U);
        advertise(2, 2, thirdId);

        // 先退后添：序列号 0 与 1 都退掉，只留序列号 2 的那条
        EXPECT_EQ(core.peerConnectionIdCount(), 1U) << "Retire Prior To=2 之后手上还留着该退的标识";
        ASSERT_EQ(client.serverRetiredConnectionIdSequences().size(), 2U) << "退回的每一条都要发一条 RETIRE_CONNECTION_ID（§5.1.2：不许不打招呼就忘掉）";
        EXPECT_EQ(client.serverRetiredConnectionIdSequences()[0], 0U);
        EXPECT_EQ(client.serverRetiredConnectionIdSequences()[1], 1U);
        // 在用的那条（握手时对端自报的源标识）被退：必须换到剩下的那条上，否则回包打在一条件作废的标识上
        EXPECT_TRUE(std::ranges::equal(core.activePeerConnectionId(), thirdId)) << "在用的标识被退了却没换：此后回包全打在一条已作废的标识上";
    }

    /**
     * @brief 退休通报上线一次、确认即销账，只有判丢才重发（§13.3）
     * @details RETIRE_CONNECTION_ID 不是「发到被确认为止」的周期通报：§13.3 写明只有携带它的包
     *          判丢才重发。若退休序列永不销账，每个后续包都会重带全部历史通报，而这种包触发确认，
     *          两端就互相喂出一串无用的包；§5.1.2 的 SHOULD 也把「未被确认的退休数」限定成要销账的量
     */
    TEST(QuicConnectionCore, SendsRetireConnectionIdOnceAndResendsItOnlyAfterLoss)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 造形与「先退后添」那条用例相同：对端用 Retire Prior To=2 收回序列号 0 与 1
        const auto advertise = [&](const std::uint64_t sequence, const std::uint64_t retirePriorTo, const std::vector<std::uint8_t> &id)
        {
            std::string              frames;
            QuicNewConnectionIdFrame frame;
            frame.sequenceNumber      = sequence;
            frame.retirePriorTo       = retirePriorTo;
            frame.connectionId        = id;
            frame.statelessResetToken = std::span<const std::uint8_t>(kPlaceholderResetToken);
            appendQuicFrame(frames, QuicFrame{frame});
            feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), Timestamp{120000});
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
        };
        const std::vector<std::uint8_t> secondId(kClientConnectionId.size(), 0x66U);
        const std::vector<std::uint8_t> thirdId(kClientConnectionId.size(), 0x77U);
        advertise(1, 0, secondId);
        advertise(2, 2, thirdId);
        ASSERT_EQ(client.serverRetiredConnectionIdSequences().size(), 2U) << "两条退休通报该各上线一次";

        // 已交付并被确认的通报不许再随后续包重带：多跑几轮平常交换，计数必须停在 2
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, Timestamp{130000 + 10000 * round});
        }
        EXPECT_EQ(client.serverRetiredConnectionIdSequences().size(), 2U) << "已交付的退休通报随每个后续包重带（§13.3 只许判丢重发）";

        // 判丢重发的那半边：黑洞掉 Application 档再触发一次退休（RPT=3 收回序列号 2），
        // 携带新通报的包全部「在路上丢了」；判丢之后它必须回到待发，放行即重新上线
        client.blackholePackets(QuicEncryptionLevel::Application);
        const std::vector<std::uint8_t> fourthId(kClientConnectionId.size(), 0x88U);
        advertise(3, 3, fourthId);
        ASSERT_EQ(client.serverRetiredConnectionIdSequences().size(), 2U) << "黑洞没兜住：新的退休通报提前交付了";

        Timestamp now{200000};
        for (int round = 0; round < 4; ++round)
        {
            exchange(core, client, now);
            const std::optional<Timestamp> deadline = core.nextTimeout();
            ASSERT_HAS_VALUE(deadline) << "第 " << round << " 轮黑洞期间没有武装定时器";
            now = *deadline;
            core.onTimeout(now);
        }
        client.clearPacketBlackhole();
        for (int round = 0; round < 3; ++round)
        {
            exchange(core, client, now + Timestamp{10000 * (round + 1)});
        }
        EXPECT_GE(client.serverRetiredConnectionIdSequences().size(), 3U) << "携带退休通报的包判丢之后没有重发（§5.1.2：不许不打招呼就忘掉）";
    }

    /**
     * @brief 本端签发的每一条连接标识都得收（§5.1.1 的 MUST accept）
     * @details 通告出去的备用标识一上线就可能出现在对端的短头里。只认握手期那一条的话，对端改用
     *          备用标识之后本端会把它的报文全丢掉——而外壳的路由表（按签发通知建的别名索引）已经
     *          把报文送到了连接手上，两层对「这条报文是不是我的」必须给出同一个结论
     */
    TEST(QuicConnectionCore, AcceptsPacketsAddressedToAnyConnectionIdItIssued)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        ASSERT_EQ(client.serverNewConnectionIds().size(), 1U) << "前置没成立：备用标识没发出来";
        const std::vector<std::uint8_t> spareId = client.serverNewConnectionIds().front().second;
        ASSERT_EQ(spareId.size(), kServerConnectionId.size());
        ASSERT_FALSE(std::ranges::equal(spareId, kServerConnectionId));

        // 对端改用它手上那条备用标识发一条 PING：服务端必须收下并回确认
        client.overrideDestinationConnectionId(spareId);
        const std::optional<std::uint64_t> acknowledgedBefore = client.largestServerAcknowledged();
        std::string                        frames;
        appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
        feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), Timestamp{130000});
        for (const auto &datagram: drain(core))
        {
            client.consume(datagram);
        }
        ASSERT_TRUE(client.largestServerAcknowledged().has_value());
        EXPECT_GT(*client.largestServerAcknowledged(), acknowledgedBefore.value_or(0)) << "打在备用标识上的报文被当成无主报文丢了（§5.1.1：签发的标识要认到对端撤回为止）";

        // 反向对照：一个本端从没签发过的标识仍必须丢弃，别把上面那条断言变成「什么都收」
        std::vector<std::uint8_t> unknownId = kServerConnectionId;
        ASSERT_FALSE(unknownId.empty());
        // 用下标而不是 back()：GCC 15 在 -O3 把 back() 内联成 data_[size-1] 后按空容器推下标 -1，
        // 报 -Werror=array-bounds；标识非空由上面这条断言钉住，翻转的仍是最后一字节
        unknownId[unknownId.size() - 1] ^= 0x01U;
        client.overrideDestinationConnectionId(unknownId);
        feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), Timestamp{140000});
        EXPECT_TRUE(drain(core).empty()) << "一条谁都没签发的标识也把报文收了：路由结论与签发记录对不上";
    }

    /**
     * @brief §19 表 3 的 Pkts 列：连接标识与路径验证这几类帧不许出现在 Initial/Handshake 包里
     * @details 表里 0x18（NEW_CONNECTION_ID）、0x19（RETIRE_CONNECTION_ID）、0x1a（PATH_CHALLENGE）
     *          的 Pkts 是 `__01`，0x07（NEW_TOKEN）与 0x1b（PATH_RESPONSE）是 `___1`；本端没有 0-RTT
     *          空间，两种写法都归并成「只许 1-RTT」。§12.4 对这类错放的处置写死了是 PROTOCOL_VIOLATION
     */
    TEST(QuicConnectionCore, RejectsConnectionIdAndPathFramesCarriedInHandshakePackets)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        const auto frameInSpaceCloses = [&](const QuicEncryptionLevel level, const std::string &frames, const std::string_view name, const bool expectClose)
        {
            QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
            InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
            finishHandshake(core, client);
            feed(core, client.buildDatagramWith(level, frames), Timestamp{120000});
            for (const auto &datagram: drain(core))
            {
                client.consume(datagram);
            }
            if (expectClose)
            {
                ASSERT_TRUE(client.serverCloseErrorCode().has_value()) << name << " 打进 Handshake 包却没被拒（§19 表 3 的 Pkts 列）";
                EXPECT_EQ(*client.serverCloseErrorCode(), 0x0AU) << name << " 该按 PROTOCOL_VIOLATION 收口（§12.4）";
            } else
            {
                EXPECT_FALSE(client.serverCloseErrorCode().has_value()) << name << " 在 1-RTT 包里是合法形态，不该被拒（原因：" << client.serverCloseReasonPhrase() << "）";
            }
        };
        const auto frameInHandshakeCloses = [&](const std::string &frames, const std::string_view name, const bool expectClose)
        { frameInSpaceCloses(QuicEncryptionLevel::Handshake, frames, name, expectClose); };

        {
            std::string                                                        frames;
            const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> token{};
            appendQuicFrame(frames, QuicFrame{QuicNewConnectionIdFrame{.sequenceNumber      = 1,
                                                                       .retirePriorTo       = 0,
                                                                       .connectionId        = std::span<const std::uint8_t>(kServerConnectionId),
                                                                       .statelessResetToken = std::span<const std::uint8_t>(token)}});
            frameInHandshakeCloses(frames, "NEW_CONNECTION_ID", true);
        }
        {
            std::string frames;
            appendQuicFrame(frames, QuicFrame{QuicRetireConnectionIdFrame{.sequenceNumber = 0}});
            frameInHandshakeCloses(frames, "RETIRE_CONNECTION_ID", true);
        }
        {
            std::string frames;
            appendQuicFrame(frames, QuicFrame{QuicPathChallengeFrame{.data = {1, 2, 3, 4, 5, 6, 7, 8}}});
            frameInHandshakeCloses(frames, "PATH_CHALLENGE", true);
        }
        {
            std::string frames;
            appendQuicFrame(frames, QuicFrame{QuicPathResponseFrame{.data = {1, 2, 3, 4, 5, 6, 7, 8}}});
            frameInHandshakeCloses(frames, "PATH_RESPONSE", true);
        }
        {
            // §19 表 3 里 0x07（NEW_TOKEN）的 Pkts 列同样是 `___1`：它是服务端在 1-RTT 里发令牌的帧，
            // 出现在 Initial/Handshake 包里即违规（§12.4）
            const std::array<std::uint8_t, 8> token{1, 2, 3, 4, 5, 6, 7, 8};
            std::string                       frames;
            appendQuicFrame(frames, QuicFrame{QuicNewTokenFrame{.token = std::span<const std::uint8_t>(token)}});
            frameInHandshakeCloses(frames, "NEW_TOKEN", true);
        }
        // 正向对照：同样一条 PATH_CHALLENGE 打进 1-RTT 包必须照常收下，门不能拦过头
        {
            std::string frames;
            appendQuicFrame(frames, QuicFrame{QuicPathChallengeFrame{.data = {1, 2, 3, 4, 5, 6, 7, 8}}});
            frameInSpaceCloses(QuicEncryptionLevel::Application, frames, "PATH_CHALLENGE(1-RTT)", false);
        }
    }

    /**
     * @brief 路径的「认证过」判据只认解得开的数据报（§9.3）
     * @details 外壳登记来源地址、跟随来源地址都拿这一格当闸：解不开的数据报照样能折出合法的
     *          路径标识，无条件登记等于给伪造迁移开门（§21.5.4）。只来过一条解得开的报文
     *          （哪怕只是探测帧）才算认证过——§8.2.2 的回应必须原路打回去，那条路得有地址。
     */
    TEST(QuicConnectionCore, MarksPathAuthenticatedOnlyForDatagramsItCouldDecrypt)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);

        const QuicPathKey               strayKey{makePathKey(0x5A)};
        const std::vector<std::uint8_t> garbageDatagram{0x40U, 0x01U, 0x02U, 0x03U, 0x04U};
        ASSERT_TRUE(core.onDatagramReceived(garbageDatagram, Timestamp{0}, std::nullopt, strayKey).has_value()) << "解不开的数据报该被静默丢弃，而不是当成协议错误";
        EXPECT_FALSE(core.isPathKeyAuthenticated(strayKey)) << "解不开的数据报把路径标成了认证过：伪造来源就能借此登记地址";

        const QuicPathKey                            arrivalKey{makePathKey(0x5B)};
        const std::vector<std::vector<std::uint8_t>> flight = client.buildFlight();
        ASSERT_FALSE(flight.empty()) << "客户端没产出 ClientHello，认证报文无从谈起";
        feedOnPath(core, flight.front(), Timestamp{1000}, arrivalKey);
        EXPECT_TRUE(core.isPathKeyAuthenticated(arrivalKey)) << "收到过解得开的 ClientHello 的路径没被标成认证过";
        EXPECT_FALSE(core.isPathKeyAuthenticated(strayKey)) << "只来过垃圾报文的路径不该沾上认证状态";
        EXPECT_FALSE(core.isPathKeyAuthenticated(makePathKey(0x5C))) << "从没来过任何报文的路径不该算认证过";
    }

    /**
     * @brief §8.2.2：收到 PATH_CHALLENGE 要原样回显，且回显打在同一条路径上、扩到 1200
     * @details 三条判据都在这一趟里核：回显的数据逐字节相同、恰好一条、且它走的路径就是挑战来的那条
     *          ——回显打到别处的话，对方在原来那条路上永远等不到验证结论（§8.2.2 第二段的理由）
     */
    TEST(QuicConnectionCore, EchoesAPathChallengeOnThePathItArrivedOn)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        const QuicPathKey                                                 probePathKey = makePathKey(0xA1);
        const std::array<std::uint8_t, kQuicPathValidationDataByteLength> probeData{9, 8, 7, 6, 5, 4, 3, 2};
        std::string                                                       frames;
        appendQuicFrame(frames, QuicFrame{QuicPathChallengeFrame{.data = probeData}});
        // 挑战自己只有 9 字节，三倍额度装不下 1200 的回显（那正是 §8.2.2 的例外分支）。补够 400 字节
        // 让额度足够，好把「扩到 1200」那半条一并验掉
        frames.append(400, '\0');
        const std::vector<std::uint8_t> challengeDatagram = client.buildDatagramWith(QuicEncryptionLevel::Application, frames);
        ASSERT_GE(challengeDatagram.size(), 400U);

        feedOnPath(core, challengeDatagram, Timestamp{130000}, probePathKey);
        const std::vector<QuicOutboundDatagram> outbound = drainMarked(core);
        ASSERT_EQ(outbound.size(), 2U) << "一条挑战应当换回两条报文：回显（§8.2.2）与它自己那份确认";
        for (const QuicOutboundDatagram &datagram: outbound)
        {
            consumeOutbound(client, datagram);
        }

        const auto responseDatagram = std::ranges::find_if(outbound, [&](const QuicOutboundDatagram &datagram) { return datagram.pathKey == probePathKey; });
        ASSERT_NE(responseDatagram, outbound.end()) << "回显没打回挑战来的那条路径上（§8.2.2：MUST be sent on the network path where the PATH_CHALLENGE was received）";
        EXPECT_GE(responseDatagram->bytes.size(), kSmallestAllowedMaximumDatagramByteLength) << "含 PATH_RESPONSE 的数据报要扩到 1200（§8.2.2）";
        ASSERT_EQ(client.serverPathResponses().size(), 1U) << "一条挑战要恰好换回一条回显（§8.2.2：MUST NOT send more than one）";
        EXPECT_TRUE(std::ranges::equal(client.serverPathResponses().front(), probeData)) << "回显的数据必须逐字节相同（§8.2.2）";

        const auto acknowledgementDatagram = std::ranges::find_if(outbound, [&](const QuicOutboundDatagram &datagram) { return datagram.pathKey != probePathKey; });
        ASSERT_NE(acknowledgementDatagram, outbound.end());
        EXPECT_TRUE(isUnspecifiedQuicPathKey(acknowledgementDatagram->pathKey)) << "一条只带探测帧的报文不该把发包目标拽到新地址上（§9.1/§9.3）";
        EXPECT_TRUE(client.serverPathChallenges().empty()) << "本端不该因一条只带探测帧的报文发起验证（§9.3 只认非探测包）";
        EXPECT_FALSE(client.serverCloseErrorCode().has_value());
    }

    /**
     * @brief §9.3：只跟「编号最高的非探测包」换地址，且验证完成前发包目标留在旧路；
     *        §9.3.3：换的时候要在原来那条路上复验
     */
    TEST(QuicConnectionCore, FollowsANewPathOnlyForAHigherNumberedNonProbingPacket)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        const QuicPathKey newPathKey = makePathKey(0xB2);

        // ① 只带 PATH_CHALLENGE 的报文不算「搬家」：回显要走新路，发包目标留在原地
        std::string probeFrames;
        appendQuicFrame(probeFrames, QuicFrame{QuicPathChallengeFrame{.data = {1, 1, 2, 2, 3, 3, 4, 4}}});
        probeFrames.append(400, '\0');
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, probeFrames), Timestamp{130000}, newPathKey);
        {
            const std::vector<QuicOutboundDatagram> outbound = drainMarked(core);
            for (const QuicOutboundDatagram &datagram: outbound)
            {
                consumeOutbound(client, datagram);
            }
            EXPECT_TRUE(client.serverPathChallenges().empty()) << "一条只带探测帧的报文把本端拽去了新地址（§9.3 只认非探测包）";
            ASSERT_EQ(client.serverPathResponses().size(), 1U);
        }

        // ② 非探测包来了：先在新路拿挑战、在旧路复验（§9.3.3）；验证完成之前发包目标留在旧路
        std::string pingFrames;
        appendQuicFrame(pingFrames, QuicFrame{QuicPingFrame{}});
        const std::vector<std::uint8_t> lateOldPathPacket = client.buildDatagramWith(QuicEncryptionLevel::Application, pingFrames); // 先编出来压着，包号更低
        const std::vector<std::uint8_t> triggerPacket     = client.buildDatagramWith(QuicEncryptionLevel::Application, pingFrames); // 包号更高，先送到
        feedOnPath(core, triggerPacket, Timestamp{140000}, newPathKey);
        const std::vector<QuicOutboundDatagram> followFlight = drainMarked(core);
        for (const QuicOutboundDatagram &datagram: followFlight)
        {
            consumeOutbound(client, datagram);
        }
        ASSERT_EQ(client.serverPathChallenges().size(), 2U) << "换地址之后要验新路（§9.3）并在原来那条活动路径上复验（§9.3.3）";
        ASSERT_EQ(followFlight.size(), 3U) << "这一批应当是：新路挑战、旧路复验、以及那条报文自己的确认";
        EXPECT_EQ(followFlight[0].pathKey, newPathKey);
        EXPECT_LT(followFlight[0].bytes.size(), kSmallestAllowedMaximumDatagramByteLength) << "三倍额度只有小报文那么多，挑战不该硬扩到 1200（§8.2.1 的例外分支）";
        EXPECT_TRUE(isUnspecifiedQuicPathKey(followFlight[1].pathKey)) << "§9.3.3：疑似迁移时必须在原来那条活动路径上也验一次";
        EXPECT_TRUE(isUnspecifiedQuicPathKey(followFlight[2].pathKey)) << "验证完成之前确认也要留在旧路：ACK 同样是非探测帧，不许先发到未验证的新地址（§9.3 的 MUST）";

        // ②b 拿候选挑战在新路回一条 PATH_RESPONSE：到这一刻才算验证完成，发包目标才切到新路
        std::string responseFrames;
        appendQuicFrame(responseFrames, QuicFrame{QuicPathResponseFrame{.data = client.serverPathChallenges().front()}});
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, responseFrames), Timestamp{145000}, newPathKey);
        for (const QuicOutboundDatagram &datagram: drainMarked(core))
        {
            consumeOutbound(client, datagram);
        }
        ASSERT_EQ(client.serverPathChallenges().size(), 3U) << "第一轮挑战没扩到 1200，验证通过后要按 §8.2.3 末段补一轮扩充的";

        // ③ 把压着的那条更旧的非探测包从原路径送进来：发包目标不能被它拽回去（§9.3 只认编号最高的那条）
        feedOnPath(core, lateOldPathPacket, Timestamp{150000}, QuicPathKey{});
        const std::vector<QuicOutboundDatagram> lateOutbound = drainMarked(core);
        for (const QuicOutboundDatagram &datagram: lateOutbound)
        {
            consumeOutbound(client, datagram);
        }
        EXPECT_EQ(client.serverPathChallenges().size(), 3U) << "一条乱序的旧包又触发了一轮验证：地址被它拽走了（§9.3）";
        ASSERT_FALSE(lateOutbound.empty());
        EXPECT_TRUE(std::ranges::all_of(lateOutbound, [&](const QuicOutboundDatagram &datagram) { return datagram.pathKey == newPathKey; })) << "更旧的包不该把发包目标拽回旧地址";
        EXPECT_FALSE(client.serverCloseErrorCode().has_value());
    }

    /**
     * @brief §8.2.3/§9.4：回应对上在途挑战才算验证通过，且此刻拥塞窗口与 RTT 估算都要重置回初值
     * @details 「确认不算验证」这条同一趟里反向钉住：这一轮挑战的确认（ACK）早就在路上跑了，
     *          但只有在 PATH_RESPONSE 到齐之后两个读数才会回到初值
     */
    TEST(QuicConnectionCore, ValidatesTheMigratedPathAndResetsCongestionAndRoundTripEstimation)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        // 前置：握手采过真样本、窗口也随确认涨过，两个读数此刻都不是初值（否则下面的断言什么都不证明）。
        // 初窗按 §7.2 的算式用本端当前的数据报上限手算：握手期的路径 MTU 探针确认过 1232 那一格，
        // 初窗因此是 10×1232 而不是 10×1200——算式写在用例里（不叫实现里那个函数），期望值才有独立来源
        const std::size_t datagramByteLength      = core.maximumDatagramPayloadByteLength();
        const std::size_t initialWindowByteLength = std::min(10 * datagramByteLength, std::max(2 * datagramByteLength, std::size_t{14720}));
        const std::size_t windowBefore            = core.congestionWindowByteLength();
        ASSERT_NE(core.roundTripTimeEstimate().smoothed, kInitialRoundTripTimeMilliseconds);
        ASSERT_GT(windowBefore, initialWindowByteLength);

        const QuicPathKey newPathKey = makePathKey(0xC3);
        std::string       frames;
        appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
        frames.append(600, '\0'); // 额度够 1200：这一轮挑战会扩充，后面不该再补一轮
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), Timestamp{130000}, newPathKey);
        for (const QuicOutboundDatagram &datagram: drainMarked(core))
        {
            consumeOutbound(client, datagram);
        }
        ASSERT_EQ(client.serverPathChallenges().size(), 2U) << "换地址之后要验新路（§9.3），同时按 §9.3.3 复验原来那条活动路径";
        // 候选那条先提的枪（装载顺序在前，到达顺序也就排第一）
        const std::array<std::uint8_t, kQuicPathValidationDataByteLength> challengeData = client.serverPathChallenges().front();

        std::string responseFrames;
        appendQuicFrame(responseFrames, QuicFrame{QuicPathResponseFrame{.data = challengeData}});
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, responseFrames), Timestamp{140000}, newPathKey);
        for (const QuicOutboundDatagram &datagram: drainMarked(core))
        {
            consumeOutbound(client, datagram);
        }

        EXPECT_EQ(core.roundTripTimeEstimate().smoothed, kInitialRoundTripTimeMilliseconds)
                << "确认新地址之后 RTT 估算没重置（§9.4 的 MUST；初值 333ms 出自 RFC 9002 §5.3 的 kInitialRtt）";
        EXPECT_EQ(core.congestionWindowByteLength(), initialWindowByteLength) << "拥塞窗口没回到初值（§9.4 的 MUST；初窗算式见 RFC 9002 §7.2）";
        EXPECT_EQ(client.serverPathChallenges().size(), 2U) << "这一轮挑战本来就扩充过，不该再补一轮 MTU 验证（§8.2.3 末段只管没扩充的那一轮）";
        EXPECT_FALSE(client.serverCloseErrorCode().has_value());
    }

    /**
     * @brief §8.2.1 末段/§8.2.3：第一轮挑战被额度卡住没扩充时，验过地址之后必须再补一轮扩充的
     */
    TEST(QuicConnectionCore, RevalidatesWithAnExpandedDatagramWhenTheFirstChallengeCouldNotBeExpanded)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        const QuicPathKey newPathKey = makePathKey(0xD4);
        std::string       frames;
        appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
        const std::vector<std::uint8_t> smallTrigger = client.buildDatagramWith(QuicEncryptionLevel::Application, frames);
        feedOnPath(core, smallTrigger, Timestamp{130000}, newPathKey);
        const std::vector<QuicOutboundDatagram> firstFlight = drainMarked(core);
        for (const QuicOutboundDatagram &datagram: firstFlight)
        {
            consumeOutbound(client, datagram);
        }

        ASSERT_EQ(client.serverPathChallenges().size(), 2U) << "换地址之后要验新路（§9.3），同时按 §9.3.3 复验原来那条活动路径";
        const auto firstChallenge = std::ranges::find_if(firstFlight, [&](const QuicOutboundDatagram &datagram)
                                                         { return datagram.pathKey == newPathKey && datagram.bytes.size() < kSmallestAllowedMaximumDatagramByteLength; });
        ASSERT_NE(firstChallenge, firstFlight.end()) << "额度装不下 1200 时挑战仍要照发小包（§8.2.1 的例外分支不是「不发」）";
        EXPECT_LE(firstChallenge->bytes.size(), 3 * smallTrigger.size()) << "打出去的字节不能超过这条路径三倍的已收额度（§9.3.1）";

        std::string responseFrames;
        appendQuicFrame(responseFrames, QuicFrame{QuicPathResponseFrame{.data = client.serverPathChallenges().front()}});
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, responseFrames), Timestamp{140000}, newPathKey);
        const std::vector<QuicOutboundDatagram> secondFlight = drainMarked(core);
        for (const QuicOutboundDatagram &datagram: secondFlight)
        {
            consumeOutbound(client, datagram);
        }

        ASSERT_EQ(client.serverPathChallenges().size(), 3U) << "第一轮没扩充过就不能算验过 MTU（§8.2.3 末段：MUST initiate another path validation with an expanded datagram）";
        EXPECT_NE(client.serverPathChallenges().back(), client.serverPathChallenges().front()) << "补的那一轮要换一份新数据";
        const auto expandedChallenge = std::ranges::find_if(secondFlight, [&](const QuicOutboundDatagram &datagram)
                                                            { return datagram.pathKey == newPathKey && datagram.bytes.size() >= kSmallestAllowedMaximumDatagramByteLength; });
        EXPECT_NE(expandedChallenge, secondFlight.end()) << "补的那一轮挑战必须扩到 1200";
    }

    /**
     * @brief §13.3/§9.4：挑战一个 PTO 没等到回应就换一份新数据重发；旧那份数据从此不再作数
     */
    TEST(QuicConnectionCore, RetransmitsTheChallengeWithFreshDataOnProbeTimeout)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        const QuicPathKey newPathKey = makePathKey(0xE5);
        const Timestamp   arrival    = Timestamp{130000};
        std::string       frames;
        appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
        frames.append(600, '\0');
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), arrival, newPathKey);
        for (const QuicOutboundDatagram &datagram: drainMarked(core))
        {
            consumeOutbound(client, datagram);
        }
        ASSERT_EQ(client.serverPathChallenges().size(), 2U) << "换地址之后要验新路（§9.3），同时按 §9.3.3 复验原来那条活动路径";
        const std::array<std::uint8_t, kQuicPathValidationDataByteLength> firstChallengeData = client.serverPathChallenges().front();

        // 一个 PTO 过后还没等到回应：换一份新数据重发（§13.3「resent with different payloads」/§9.4 末段）
        const Timestamp challengeSentTime = arrival + kServerSendLatency;
        core.onTimeout(challengeSentTime + core.probeTimeoutPeriod() + Timestamp{1000});
        for (const QuicOutboundDatagram &datagram: drainMarked(core))
        {
            consumeOutbound(client, datagram);
        }
        ASSERT_EQ(client.serverPathChallenges().size(), 3U) << "探测超时之后没换新挑战重发";
        EXPECT_NE(client.serverPathChallenges().back(), firstChallengeData) << "重发必须换一份新数据（§13.3：同一份重发没有意义）";

        // 拿旧数据回话：对不上任何在途挑战，不该验过（§8.2.3 的判据是「与发过的挑战逐字节相同」）
        std::string staleResponseFrames;
        appendQuicFrame(staleResponseFrames, QuicFrame{QuicPathResponseFrame{.data = firstChallengeData}});
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, staleResponseFrames), Timestamp{150000}, newPathKey);
        for (const QuicOutboundDatagram &datagram: drainMarked(core))
        {
            consumeOutbound(client, datagram);
        }
        EXPECT_NE(core.roundTripTimeEstimate().smoothed, kInitialRoundTripTimeMilliseconds) << "一份对不上在途挑战的回应把路径验过了";

        // 拿新数据回话：这次才该验过
        std::string freshResponseFrames;
        appendQuicFrame(freshResponseFrames, QuicFrame{QuicPathResponseFrame{.data = client.serverPathChallenges().back()}});
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, freshResponseFrames), Timestamp{160000}, newPathKey);
        for (const QuicOutboundDatagram &datagram: drainMarked(core))
        {
            consumeOutbound(client, datagram);
        }
        EXPECT_EQ(core.roundTripTimeEstimate().smoothed, kInitialRoundTripTimeMilliseconds) << "回应的正是在途挑战那份数据却没验过（§8.2.3）";
    }

    /**
     * @brief §8.2.4/§9.3.2：放弃时限之前一直算验证中；越过之后退回上一个已验证地址，连接继续
     */
    TEST(QuicConnectionCore, RevertsToTheValidatedPathWhenValidationIsAbandoned)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        const QuicPathKey newPathKey = makePathKey(0xF6);
        const Timestamp   arrival    = Timestamp{130000};
        std::string       frames;
        appendQuicFrame(frames, QuicFrame{QuicPingFrame{}});
        frames.append(600, '\0');
        feedOnPath(core, client.buildDatagramWith(QuicEncryptionLevel::Application, frames), arrival, newPathKey);
        for (const QuicOutboundDatagram &datagram: drainMarked(core))
        {
            consumeOutbound(client, datagram);
        }
        ASSERT_EQ(client.serverPathChallenges().size(), 2U) << "换地址之后要验新路（§9.3），同时按 §9.3.3 复验原来那条活动路径";
        const Timestamp challengeSentTime = arrival + kServerSendLatency;

        // 只带探测帧的报文：回显要走它来的那条路；确认走本端当前发包目标，而验证未完成时它仍留在
        // 旧路（§9.3 的 MUST）。两次探测各编一份（同一份交两遍会被包号去重挡下，那样什么也验不到）
        std::string probeFrames;
        appendQuicFrame(probeFrames, QuicFrame{QuicPathChallengeFrame{.data = {5, 5, 5, 5, 6, 6, 6, 6}}});
        const std::vector<std::uint8_t> firstProbingDatagram  = client.buildDatagramWith(QuicEncryptionLevel::Application, probeFrames);
        const std::vector<std::uint8_t> secondProbingDatagram = client.buildDatagramWith(QuicEncryptionLevel::Application, probeFrames);

        // 未到 §8.2.4 的期限（3×max(当前 PTO, 按 kInitialRtt 的 PTO) ≈ 3.07 秒）：验证照旧。
        // 只带探测帧的报文换回的回显走新路，ACK 等非探测帧仍走旧路——验证完成之前不许向新地址
        // 发非探测帧（§9.3 的 MUST）
        core.onTimeout(challengeSentTime + std::chrono::milliseconds{2900});
        feedOnPath(core, firstProbingDatagram, Timestamp{3000000}, newPathKey);
        {
            const std::vector<QuicOutboundDatagram> outbound = drainMarked(core);
            for (const QuicOutboundDatagram &datagram: outbound)
            {
                consumeOutbound(client, datagram);
            }
            ASSERT_FALSE(outbound.empty());
            EXPECT_TRUE(std::ranges::any_of(outbound, [&](const QuicOutboundDatagram &datagram) { return datagram.pathKey == newPathKey; }))
                    << "回显仍要打在挑战来的那条路径上（§8.2.2）";
            EXPECT_TRUE(std::ranges::any_of(outbound, [&](const QuicOutboundDatagram &datagram) { return isUnspecifiedQuicPathKey(datagram.pathKey); }))
                    << "验证完成之前确认不能发到未验证的新地址上（§9.3 的 MUST）";
        }

        // 越过期限：放弃并退回上一个已验证地址（§8.2.4 → §9.3.2）
        core.onTimeout(challengeSentTime + std::chrono::milliseconds{3200});
        feedOnPath(core, secondProbingDatagram, Timestamp{3300000}, newPathKey);
        {
            const std::vector<QuicOutboundDatagram> outbound = drainMarked(core);
            for (const QuicOutboundDatagram &datagram: outbound)
            {
                consumeOutbound(client, datagram);
            }
            EXPECT_TRUE(std::ranges::any_of(outbound, [&](const QuicOutboundDatagram &datagram) { return datagram.pathKey == newPathKey; }))
                    << "回显仍要打在挑战来的那条路径上（§8.2.2）";
            EXPECT_TRUE(std::ranges::any_of(outbound, [&](const QuicOutboundDatagram &datagram) { return isUnspecifiedQuicPathKey(datagram.pathKey); }))
                    << "放弃之后回包没退回上一个已验证地址（§9.3.2 的 MUST revert）";
        }
        EXPECT_FALSE(core.isFinished()) << "还有可退的已验证地址，不该就此收口";
        EXPECT_FALSE(client.serverCloseErrorCode().has_value()) << "退回旧地址是正常路径，不是收口";
    }

    /**
     * @brief §9.3.2 末段：一个已验证地址都没有（握手还没确认）时验证失败，只能静默收口
     * @details 这条只在「对端在握手确认前就换地址」的窗口里成立：服务端的地址验证要等握手确认
     *          （§8.1.4），那之前 m_validatedPathKey 一直是空的。静默＝不发 CONNECTION_CLOSE
     */
    TEST(QuicConnectionCore, ClosesSilentlyWhenNoValidatedPathIsLeftToFallBackTo)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        exchange(core, client, Timestamp{0}); // 只跑第一轮：对端还没确认过 Handshake 空间的包，握手尚未确认

        // 客户端第二趟的握手字节从新地址来：只喂飞行、不喂确认，免得顺手把握手确认掉
        const QuicPathKey newPathKey = makePathKey(0x57);
        for (const auto &datagram: client.buildFlight())
        {
            feedOnPath(core, datagram, Timestamp{20000}, newPathKey);
        }

        core.onTimeout(Timestamp{4'000'000}); // 越过 3×max(当前 PTO, 按 kInitialRtt 的 PTO) 的放弃期限
        EXPECT_TRUE(core.isFinished()) << "没有已验证地址可退时该静默收口（§9.3.2 末段）";
        EXPECT_TRUE(drainMarked(core).empty()) << "静默收口不该留下任何待发报文";
        EXPECT_FALSE(client.sawConnectionClose()) << "静默收口不许发 CONNECTION_CLOSE";
    }

    /**
     * @brief 收到对端 CONNECTION_CLOSE 时，待发队列里已积压的报文一并作废（§10.2.2）
     * @details 收包与定时两条 flush 交错时，进入 closing 之前排队的 ACK 仍会留在 deque 里；
     *          先证明「欠 ACK ⇒ drive 会排队」这条通道是通的，再在同样欠着 ACK 时喂一条 CLOSE。
     */
    TEST(QuicConnectionCore, PeerConnectionCloseDropsQueuedDatagrams)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        QuicConnectionCore core(makeServerConfiguration(*serverContext.get()));
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);

        // 第一轮：对端 PING 让本端欠一条 ACK，drive 把它排进待发队列（这一步同时校准通道是否通）
        ASSERT_TRUE(core.onDatagramReceived(client.buildPing(QuicEncryptionLevel::Application), Timestamp{70000}).has_value());
        core.drive(Timestamp{71000});
        const std::vector<QuicOutboundDatagram> firstAcknowledgement = drainMarked(core);
        ASSERT_FALSE(firstAcknowledgement.empty()) << "欠着 ACK 却没有产出，下面那条断言就证明不了任何事";
        for (const QuicOutboundDatagram &datagram: firstAcknowledgement)
        {
            consumeOutbound(client, datagram);
        }

        // 第二轮：同样欠一条 ACK，这次取走之前先让对端收口
        ASSERT_TRUE(core.onDatagramReceived(client.buildPing(QuicEncryptionLevel::Application), Timestamp{72000}).has_value());
        core.drive(Timestamp{73000});
        std::string closeFrames;
        appendQuicFrame(closeFrames, QuicFrame{QuicConnectionCloseFrame{0, std::nullopt, std::span<const std::uint8_t>{}}});
        ASSERT_TRUE(core.onDatagramReceived(client.buildDatagramWith(QuicEncryptionLevel::Application, closeFrames), Timestamp{74000}).has_value());

        EXPECT_TRUE(core.isFinished()) << "收口之后仍留着积压报文，收包与定时两条 flush 会把它发出去";
        EXPECT_TRUE(drainMarked(core).empty()) << "进入 closing 之后还取出了待发报文（§10.2.2 不许再发非 CLOSE 包）";
    }

    /**
     * @brief §10.3.2：令牌 = HMAC-SHA256(静态密钥, 标识) 截前 16 字节
     * @details 期望值用 Python 的 `hmac.new(key, cid, hashlib.sha256)` 现算（独立实现、钉在下面的
     *          常量里）：拿本仓的派生函数自己给自己出题，算错了也看不出来——而这一格算错的症状是
     *          「对端收到重置却认不出」，两侧各自的用例都还能全绿
     */
    TEST(QuicConnectionCore, DerivesStatelessResetTokensAsHmacSha256TruncatedTo16Bytes)
    {
        const std::vector<std::uint8_t> key          = makeBytesFromHex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
        const std::vector<std::uint8_t> connectionId = makeBytesFromHex("0610c9aedfc9e2edb1");
        // python3 -c "import hmac,hashlib;print(hmac.new(bytes(range(32)), bytes.fromhex('0610c9aedfc9e2edb1'), hashlib.sha256).hexdigest()[:32])"
        const std::vector<std::uint8_t> expected = makeBytesFromHex("4241012b5e9ede902bfa9b6441670c0e");

        EXPECT_TRUE(std::ranges::equal(deriveQuicStatelessResetToken(key, connectionId), expected))
                << "派生出来的不是 HMAC-SHA256(静态密钥, 标识) 的前 16 字节（RFC 9000 §10.3.2）";

        // 密钥短于 16 字节＝算不出来：交全零由调用方按「这一档没开」处置。全零令牌绝不能拿去比对，
        // 否则「末尾 16 个零字节」的报文就成了一条人人可发的掐线指令
        const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> zeroToken{};
        EXPECT_TRUE(std::ranges::equal(deriveQuicStatelessResetToken(std::span<const std::uint8_t>(key).first(8), connectionId), zeroToken));
    }

    /**
     * @brief 通告的令牌必须配在它自己那条标识上：拿错标识去派生，对端收到重置认不出
     * @details 两处来源都要核：NEW_CONNECTION_ID 里那条（新标识自己的令牌）与传输参数里那条
     *          （握手标识的令牌，§10.3 的 0x02 项）。期望值用一个固定的静态密钥现算——
     *          密钥固定，令牌也就是个常量，可以直接拿 Python 算一遍钉住
     */
    TEST(QuicConnectionCore, AttachesEachAdvertisedTokenToItsOwnConnectionId)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        QuicConnectionCoreConfiguration configuration = makeServerConfiguration(*serverContext.get());
        configuration.statelessResetKey               = std::vector<std::uint8_t>(32, 0x7CU); // 固定密钥，令牌因此是可预算的常量
        QuicConnectionCore core(configuration);
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        ASSERT_EQ(client.serverNewConnectionIds().size(), 1U) << "前置没成立：备用标识没发出来";
        ASSERT_EQ(client.serverNewConnectionIdTokens().size(), 1U);
        const std::vector<std::uint8_t> spareId            = client.serverNewConnectionIds().front().second;
        const auto                      expectedSpareToken = deriveQuicStatelessResetToken(configuration.statelessResetKey, spareId);
        EXPECT_TRUE(std::ranges::equal(client.serverNewConnectionIdTokens().front(), expectedSpareToken))
                << "通告的令牌不是「HMAC(密钥, 那条标识)」——对端照它比对，真重置来了认不出";

        // 握手那条（序列号 0）的令牌在传输参数里：同一把密钥、同一条标识，
        // python3 -c "import hmac,hashlib;print(hmac.new(bytes([0x7c])*32, bytes.fromhex('f0eec687a7eb7f48c311'), hashlib.sha256).hexdigest()[:32])"
        const std::vector<std::uint8_t> expectedHandshakeToken = makeBytesFromHex("5b60aa9563883cc7aceb9883d8f1fdee");
        ASSERT_TRUE(client.serverTransportParameterToken().has_value())
                << "服务端传输参数里没有无状态重置令牌（§10.3 的 0x02 项）：客户端在收到任何 NEW_CONNECTION_ID 之前对重置是聋的";
        EXPECT_TRUE(std::ranges::equal(*client.serverTransportParameterToken(), expectedHandshakeToken)) << "传输参数里那份令牌不是按握手标识派生的";
    }

    /**
     * @brief 没带过令牌的标识：末尾 16 个零字节不许当成重置（§10.3.1 只许认对端真发过来的令牌）
     * @details 「令牌全零」与「压根没有令牌」在结构里长得一样，差一个布尔标记。少掉那个标记，
     *          一条末尾 16 个零字节的报文就成了一条人人可发的掐线指令；而握手那条标识从来没带过
     *          令牌（客户端不许发 §18.2 的 0x02 参数），这里盯的正是它
     */
    TEST(QuicConnectionCore, DoesNotTreatSixteenZeroBytesAsAResetForATokenlessConnectionId)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        bool                            isResetDetected = false;
        QuicConnectionCoreConfiguration configuration   = makeServerConfiguration(*serverContext.get());
        configuration.onStatelessResetDetected          = [&isResetDetected] { isResetDetected = true; };
        QuicConnectionCore core(configuration);
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        std::vector<std::uint8_t> zeroTailed(60, 0x5AU);
        std::fill(zeroTailed.end() - static_cast<std::ptrdiff_t>(kQuicStatelessResetTokenByteLength), zeroTailed.end(), 0x00U);
        feed(core, zeroTailed, Timestamp{130000});
        EXPECT_FALSE(isResetDetected) << "末尾 16 个零字节的报文把连接掐断了：没令牌的标识被按「全零令牌」放行了";
        EXPECT_FALSE(core.isFinished());
    }

    /**
     * @brief §10.3.1：末 16 字节对上在册令牌即进 draining——不再发任何报文、也不回 CLOSE
     */
    TEST(QuicConnectionCore, ClosesQuietlyWhenAStatelessResetArrives)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        bool                            isResetDetected = false;
        QuicConnectionCoreConfiguration configuration   = makeServerConfiguration(*serverContext.get());
        configuration.onStatelessResetDetected          = [&isResetDetected] { isResetDetected = true; };
        QuicConnectionCore core(configuration);
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        // 在用的那条必须是「带过令牌」的那条：把握手那条退掉，让带令牌的新标识顶上
        // （§10.3.1 的 MUST NOT：不许拿没用过的标识的令牌放行，反过来说在用的那条必须认得出来）
        const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> token{0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F};
        const std::vector<std::uint8_t>                                    activeId(kClientConnectionId.size(), 0x66U);
        advertisePeerConnectionId(core, client, 1, 1, activeId, token, Timestamp{120000});
        ASSERT_TRUE(std::ranges::equal(core.activePeerConnectionId(), activeId)) << "前置没成立：在用的标识没换到带令牌的那条上";

        feed(core, makeStatelessResetShapedDatagram(token), Timestamp{130000});
        EXPECT_TRUE(isResetDetected) << "对上令牌没通知外壳（§10.3.1 的判据是末 16 字节逐字节相同）";
        EXPECT_TRUE(core.isFinished()) << "对上令牌要进 draining（§10.3.1 末段）";
        EXPECT_TRUE(drainMarked(core).empty()) << "draining 之后还有产出";

        // 之后再来一条正常报文也一样：这条连接「不再发任何东西」
        std::string pingFrames;
        appendQuicFrame(pingFrames, QuicFrame{QuicPingFrame{}});
        feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, pingFrames), Timestamp{140000});
        EXPECT_TRUE(drainMarked(core).empty()) << "draining 之后又往这条连接上发包了";
    }

    /**
     * @brief 令牌只差一比特就不算：连接照常活着（§10.3.1 的判据是逐字节相同，不是「像」）
     */
    TEST(QuicConnectionCore, KeepsTheConnectionWhenATokenShapedDatagramDoesNotMatch)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        bool                            isResetDetected = false;
        QuicConnectionCoreConfiguration configuration   = makeServerConfiguration(*serverContext.get());
        configuration.onStatelessResetDetected          = [&isResetDetected] { isResetDetected = true; };
        QuicConnectionCore core(configuration);
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> token{0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F};
        const std::vector<std::uint8_t>                                    activeId(kClientConnectionId.size(), 0x77U);
        advertisePeerConnectionId(core, client, 1, 1, activeId, token, Timestamp{120000});
        ASSERT_TRUE(std::ranges::equal(core.activePeerConnectionId(), activeId));

        std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> nearMissToken = token;
        nearMissToken.front() ^= 0x01U;
        feed(core, makeStatelessResetShapedDatagram(nearMissToken), Timestamp{130000});
        EXPECT_FALSE(isResetDetected) << "差一个比特的令牌也算数了（§10.3.1 的判据是逐字节相同）";
        EXPECT_FALSE(core.isFinished()) << "没对上令牌的连接被掐断了";

        // 连接照常：一条正常报文仍换得回确认
        std::string pingFrames;
        appendQuicFrame(pingFrames, QuicFrame{QuicPingFrame{}});
        feed(core, client.buildDatagramWith(QuicEncryptionLevel::Application, pingFrames), Timestamp{140000});
        EXPECT_FALSE(drainMarked(core).empty()) << "没对上令牌的那条报文把这条连接也废了";
    }

    /**
     * @brief §10.3.1 的 MUST NOT：退休标识的令牌不许再拿来比对
     * @details 「退役即失效」（§10.3 第二段：令牌随标识被 RETIRE 而作废）。旧令牌还能掐断连接的话，
     *          一个还记得旧令牌的旁观者就等于握着一条永不过期的掐线指令
     */
    TEST(QuicConnectionCore, DoesNotHonorTheTokenOfARetiredConnectionId)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);

        bool                            isResetDetected = false;
        QuicConnectionCoreConfiguration configuration   = makeServerConfiguration(*serverContext.get());
        configuration.onStatelessResetDetected          = [&isResetDetected] { isResetDetected = true; };
        QuicConnectionCore core(configuration);
        InMemoryQuicClient client(*clientContext.get(), kClientConnectionId);
        finishHandshake(core, client);
        exchange(core, client, Timestamp{70000});

        const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> retiredToken{0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
                                                                                        0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F};
        const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> currentToken{0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
                                                                                        0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F};
        const std::vector<std::uint8_t>                                    firstAdvertisedId(kClientConnectionId.size(), 0x88U);
        const std::vector<std::uint8_t>                                    secondAdvertisedId(kClientConnectionId.size(), 0x99U);
        advertisePeerConnectionId(core, client, 1, 1, firstAdvertisedId, retiredToken, Timestamp{120000});
        advertisePeerConnectionId(core, client, 2, 2, secondAdvertisedId, currentToken, Timestamp{121000});
        ASSERT_TRUE(std::ranges::equal(core.activePeerConnectionId(), secondAdvertisedId)) << "前置没成立：在用的标识不是最后那条";

        feed(core, makeStatelessResetShapedDatagram(retiredToken), Timestamp{130000});
        EXPECT_FALSE(isResetDetected) << "一条已经退休的标识的令牌还能掐断连接（§10.3.1 的 MUST NOT）";
        EXPECT_FALSE(core.isFinished());

        feed(core, makeStatelessResetShapedDatagram(currentToken), Timestamp{131000});
        EXPECT_TRUE(isResetDetected) << "在用的那条标识的令牌反倒不认了";
        EXPECT_TRUE(core.isFinished());
    }
} // namespace AsynGyanis::Net
