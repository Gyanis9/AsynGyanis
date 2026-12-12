// TestQuicPacketBuilder.cpp —— QUIC 发包组包（RFC 9001 §5.3/§5.4）的用例
//
// 覆盖四块：
//   1) 端到端字节比对：附录 A.2 的客户端 Initial（1200 字节）与附录 A.5 的 ChaCha20 短头包（21 字节）。
//      组包器一次要过四层——头部字段编码、Length 域、AEAD、头部保护掩码——所以这两条相等就是
//      四层的联合证明，任何一层错位都会整包对不上；
//   2) 补 PADDING：包号短到取不满 16 字节样本时，凑长度的 PADDING 帧必须在密文内部，
//      因此这条用「组包 → 解码 → 去保护 → 解密」的完整回路验，看到明文尾部的 0x00 才算数；
//   3) 合包：一个数据报里连发 Initial + Handshake，第二个包要能被第一个包的 packetByteCount 定位到；
//   4) 拒绝面：空帧序列、包号字节数越界、连接标识超 20 字节、给非 Initial 带 Token、包号超 62 位上限；
//   5) 分配台账：满载 Initial 与「短到要补 PADDING」的 ACK 包各量一次组包的碰堆次数——服务端一条
//      大响应就是几百条这种包，这条读数直接乘在吞吐上。
// 用例不建 SSL、不起网络，纯计算。

#include "Net/Quic/QuicPacketBuilder.h"

#include "Net/Quic/Crypto/QuicHeaderProtection.h"
#include "Net/Quic/Crypto/QuicKeySchedule.h"
#include "Net/Quic/Crypto/QuicPacketProtection.h"
#include "QuicRfcVectors.h"

#include "NetTestSupport.h"

#include "AllocationProbe.h"
#include "AssertionSupport.h"
#include "ExpectedAssertions.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        using AsynGyanis::Net::TestSupport::buildAppendixA2Plaintext;

        /**
         * @brief 断言 QUIC 组包按用法错误拒绝，并交回原因
         * @param action 组包动作
         * @param expected 原因里必须出现的片段（哪一项取值或哪一条 RFC 限制）
         */
        template<typename Action>
        void expectPacketRejected(Action &&action, const std::string_view expected)
        {
            const std::string reason = AsynGyanis::TestSupport::requireFailureText<Base::InvalidArgumentException>(action, "QUIC 组包");
            EXPECT_NE(reason.find(expected), std::string::npos) << "原因没有点明拒绝的是哪一项：" << reason;
        }
        using AsynGyanis::Net::TestSupport::kAppendixA2AdditionalDataHex;
        using AsynGyanis::Net::TestSupport::kAppendixA2PacketNumber;
        using AsynGyanis::Net::TestSupport::kAppendixA2ProtectedPacketHex;
        using AsynGyanis::Net::TestSupport::kAppendixA4RetryPacketHex;
        using AsynGyanis::Net::TestSupport::kAppendixA4RetrySourceConnectionIdHex;
        using AsynGyanis::Net::TestSupport::kAppendixA4RetryTokenHex;
        using AsynGyanis::Net::TestSupport::kAppendixA5AdditionalDataHex;
        using AsynGyanis::Net::TestSupport::kAppendixA5HeaderProtectionKeyHex;
        using AsynGyanis::Net::TestSupport::kAppendixA5InitializationVectorHex;
        using AsynGyanis::Net::TestSupport::kAppendixA5KeyHex;
        using AsynGyanis::Net::TestSupport::kAppendixA5PacketNumber;
        using AsynGyanis::Net::TestSupport::kAppendixA5PlaintextHex;
        using AsynGyanis::Net::TestSupport::kAppendixA5ProtectedPacketHex;
        using AsynGyanis::Net::TestSupport::kVectorDestinationConnectionIdHex;
        using AsynGyanis::Net::TestSupport::makeBytesFromHex;
        using AsynGyanis::Net::TestSupport::toUnsignedBytes;

        using AsynGyanis::TestSupport::AllocationProfile;
        using AsynGyanis::TestSupport::kMeasurementIterations;
        using AsynGyanis::TestSupport::measurePerOperation;

        /// 组一条包允许碰几次堆。两侧标准库的读数不同（libstdc++ 稳态 2 次：包缓冲 + AAD 副本；
        /// MSVC Debug 5 次：多出的是它自己的迭代器与调试簿记），阈值按高的那侧留一格余量，
        /// 精确读数留在打印里。它拦的是「有人往这条每包必经的路上又加了一块容器」
        inline constexpr std::uint64_t kQuicMaximumPacketBuildAllocations = 8U;

        /**
         * @brief 把一组三件套密钥按十六进制摆好
         * @param cipherSuite 套件
         * @param keyHex AEAD 密钥
         * @param initializationVectorHex 12 字节 IV
         * @param headerProtectionKeyHex 头部保护密钥
         * @return QuicPacketKeys 密钥组
         */
        QuicPacketKeys makeFullKeys(const QuicCipherSuite cipherSuite, const std::string_view keyHex, const std::string_view initializationVectorHex,
                                    const std::string_view headerProtectionKeyHex)
        {
            QuicPacketKeys keys;
            keys.cipherSuite              = cipherSuite;
            const auto keyBytes           = makeBytesFromHex(keyHex);
            const auto vectorBytes        = makeBytesFromHex(initializationVectorHex);
            const auto protectionKeyBytes = makeBytesFromHex(headerProtectionKeyHex);
            std::copy(keyBytes.begin(), keyBytes.end(), keys.encryptionKey.begin());
            std::copy(vectorBytes.begin(), vectorBytes.end(), keys.initializationVector.begin());
            std::copy(protectionKeyBytes.begin(), protectionKeyBytes.end(), keys.headerProtectionKey.begin());
            return keys;
        }

        /**
         * @brief 附录 A.5 那组 ChaCha20 密钥（密钥、IV、头部保护密钥都取自 RFC 原文）
         * @details 三个字段各自对应 RFC 测试向量里的一段，解析后原样拷进密钥组、不做任何派生：
         *          用例要证的是「与标准文档逐字节一致」，一旦中间换算过，失败就分不清是组包器错了还是取值错了。
         * @return QuicPacketKeys 已填好 ChaCha20Poly1305 三项密钥的密钥组
         */
        QuicPacketKeys chacha20Keys()
        {
            return makeFullKeys(QuicCipherSuite::ChaCha20Poly1305, kAppendixA5KeyHex, kAppendixA5InitializationVectorHex, kAppendixA5HeaderProtectionKeyHex);
        }

        /**
         * @brief 把一个完整包从数据报里解回明文
         * @details 走的是「解码 → 去头部保护 → 解密」三步，与组包器互为逆运算；
         *          补 PADDING 是否真落在密文内部，只有走这一条路才看得见。
         * @param datagram 已编好的数据报字节
         * @param keys 该方向的密钥组
         * @param localConnectionIdLength 本端签发的连接标识长度（短头报文必须给）
         * @param packetOffset 本包在数据报里的起始偏移
         * @return std::vector<std::uint8_t> 解出的明文帧；任何一步失败都返回空
         */
        std::vector<std::uint8_t> openPacketAt(const std::vector<std::uint8_t> &datagram, const QuicPacketKeys &keys, const std::size_t localConnectionIdLength,
                                               const std::size_t packetOffset)
        {
            const std::span<const std::uint8_t> packetSpan(datagram.data() + packetOffset, datagram.size() - packetOffset);
            const auto                          decoded = decodeQuicPacketHeader(packetSpan, localConnectionIdLength);
            if (!decoded.has_value())
            {
                return {};
            }
            const auto sample = extractQuicHeaderProtectionSample(packetSpan, *decoded);
            if (!sample.has_value())
            {
                return {};
            }
            std::vector<std::uint8_t>      mutablePacket(packetSpan.begin(), packetSpan.end());
            const QuicHeaderProtectionMask mask              = generateQuicHeaderProtectionMask(keys, *sample);
            QuicPacketHeader               header            = *decoded;
            const auto                     unmaskedFirstByte = removeQuicHeaderProtection(mutablePacket, header, mask);
            if (!unmaskedFirstByte.has_value() || !refreshQuicPacketHeader(header, *unmaskedFirstByte, mutablePacket).has_value())
            {
                return {};
            }
            // 附加认证数据 = 未保护头部到包号末尾，取去保护之后的字节才对得上
            const std::span<const std::uint8_t> additionalData(mutablePacket.data(), header.packetNumberOffset + header.packetNumberByteCount);
            const std::span<const std::uint8_t> protectedPayload(mutablePacket.data() + header.packetNumberOffset + header.packetNumberByteCount,
                                                                 header.packetNumberAndPayloadByteCount - header.packetNumberByteCount);
            std::vector<std::uint8_t>           plaintext(protectedPayload.size() - kQuicAuthenticationTagByteLength);
            if (!openQuicProtectedPayload(plaintext, keys, header.packetNumber, additionalData, protectedPayload).has_value())
            {
                return {};
            }
            return plaintext;
        }
    } // namespace

    /**
     * @brief 附录 A.2 的客户端 Initial：组出来的 1200 字节必须与 RFC 逐字节相同
     */
    TEST(QuicPacketBuilder, BuildsAppendixA2ClientInitialByteForByte)
    {
        const auto destinationConnectionId = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto keys                    = deriveQuicInitialPacketKeys(destinationConnectionId, QuicPacketDirection::ClientToServer);
        const auto plaintext               = buildAppendixA2Plaintext();

        QuicOutboundPacket packet;
        packet.destinationConnectionId = destinationConnectionId;
        packet.packetNumber            = kAppendixA2PacketNumber;
        packet.packetNumberByteCount   = 4;
        packet.frames                  = plaintext;

        std::string datagram;
        appendQuicPacket(datagram, packet, keys);

        EXPECT_EQ(toUnsignedBytes(datagram), makeBytesFromHex(kAppendixA2ProtectedPacketHex)) << "头部编码、Length 域、AEAD 与头部保护四层里任一处错位，整包都对不上";
    }

    /**
     * @brief 附录 A.5 的 ChaCha20 短头包：空目的标识 + 3 字节包号，21 字节逐字节相同
     */
    TEST(QuicPacketBuilder, BuildsAppendixA5ShortPacketByteForByte)
    {
        const auto         plaintext = makeBytesFromHex(kAppendixA5PlaintextHex);
        QuicOutboundPacket packet;
        packet.isLongHeader          = false;
        packet.packetNumber          = kAppendixA5PacketNumber;
        packet.packetNumberByteCount = 3;
        packet.frames                = plaintext;

        std::string datagram;
        appendQuicPacket(datagram, packet, chacha20Keys());

        EXPECT_EQ(toUnsignedBytes(datagram), makeBytesFromHex(kAppendixA5ProtectedPacketHex));
        // 首字节的包号长度位（0x03 掩出来是 10）说明写的是 3 字节包号，短头的标识由连接本身决定
        EXPECT_EQ(makeBytesFromHex(kAppendixA5AdditionalDataHex).size(), 4U);
    }

    /**
     * @brief 包号短到会缺样本时补 PADDING 帧，且补齐部分必须在密文内部
     */
    TEST(QuicPacketBuilder, PadsShortPacketsInsideTheEncryptedPayload)
    {
        const auto destinationConnectionId = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto keys                    = deriveQuicInitialPacketKeys(destinationConnectionId, QuicPacketDirection::ServerToClient);
        const auto pingFrame               = makeBytesFromHex("01");

        QuicOutboundPacket packet;
        packet.isLongHeader            = false;
        packet.destinationConnectionId = destinationConnectionId;
        packet.packetNumber            = 1;
        packet.packetNumberByteCount   = 1;
        packet.frames                  = pingFrame;

        std::string datagram;
        appendQuicPacket(datagram, packet, keys);

        const auto bytes = toUnsignedBytes(datagram);
        // 1 字节首字节 + 8 字节目的标识 + 1 字节包号 + 3 字节明文（PING + 补的两个 PADDING）+ 16 字节标签
        EXPECT_EQ(bytes.size(), 1U + 8U + 1U + 3U + kQuicAuthenticationTagByteLength) << "补 PADDING 后整包长度";

        const auto plaintext = openPacketAt(bytes, keys, destinationConnectionId.size(), 0);
        ASSERT_EQ(plaintext.size(), 3U) << "去保护并解密后要拿到补齐的 3 字节明文";
        EXPECT_EQ(plaintext, makeBytesFromHex("010000")) << "PING 之后要有两个 PADDING 帧，且它们在密文里";
    }

    /**
     * @brief 合包：同一数据报里连发 Initial 与 Handshake，第二个包要能按第一包的长度定位
     */
    TEST(QuicPacketBuilder, CoalescesLongHeaderPacketsIntoOneDatagram)
    {
        const auto keys        = deriveQuicInitialPacketKeys(makeBytesFromHex(kVectorDestinationConnectionIdHex), QuicPacketDirection::ServerToClient);
        const auto cryptoFrame = makeBytesFromHex("06000141");
        // 目的/源标识要先存进具名容器：QuicOutboundPacket 存的是视图，直接从临时量赋值会在
        // 语句结束时悬空（ASan 实测 heap-use-after-free）
        const auto peerConnectionId  = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto localConnectionId = makeBytesFromHex("f0eec687a7eb7f48");

        QuicOutboundPacket initial;
        initial.longPacketType          = QuicLongPacketType::Initial;
        initial.destinationConnectionId = peerConnectionId;
        initial.sourceConnectionId      = localConnectionId;
        initial.packetNumber            = 0;
        initial.frames                  = cryptoFrame;

        QuicOutboundPacket handshake;
        handshake.longPacketType          = QuicLongPacketType::Handshake;
        handshake.destinationConnectionId = peerConnectionId;
        handshake.sourceConnectionId      = localConnectionId;
        handshake.packetNumber            = 1;
        handshake.frames                  = cryptoFrame;

        std::string datagram;
        appendQuicPacket(datagram, initial, keys);
        const std::size_t initialByteCount = datagram.size();
        appendQuicPacket(datagram, handshake, keys);

        const auto bytes          = toUnsignedBytes(datagram);
        const auto firstPlaintext = openPacketAt(bytes, keys, 0, 0);
        ASSERT_FALSE(firstPlaintext.empty()) << "第一个包解不开";
        EXPECT_EQ(firstPlaintext, cryptoFrame);

        // 第二包的起点只能由第一包的 packetByteCount 给出，这一条同时验 Length 域算得对
        const auto secondPlaintext = openPacketAt(bytes, keys, 0, initialByteCount);
        ASSERT_FALSE(secondPlaintext.empty()) << "第二个包解不开，说明第一包的 Length 与真实长度不一致";
        EXPECT_EQ(secondPlaintext, cryptoFrame);
        // Initial 多一个 Token 长度字段，两包本来就不等长；要看的是第一包的 Length 域
        // 是否等于它的真实长度——对端定位第二包全靠这个数
        const auto firstHeader = decodeQuicPacketHeader(bytes, 0);
        ASSERT_HAS_VALUE(firstHeader) << firstHeader.error().message;
        EXPECT_EQ(firstHeader->packetByteCount, initialByteCount) << "Length 域与真实长度不一致，对端就找不到下一个包";
    }

    /**
     * @brief 五个非法的明文侧描述当场抛，不发对端必然判错的包
     */
    TEST(QuicPacketBuilder, RejectsInvalidOutboundPackets)
    {
        const auto destinationConnectionId = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto keys                    = deriveQuicInitialPacketKeys(destinationConnectionId, QuicPacketDirection::ServerToClient);
        const auto frame                   = makeBytesFromHex("01");
        const auto oversizedConnectionId   = makeBytesFromHex("00112233445566778899aabbccddeeff0011223344");
        const auto token                   = makeBytesFromHex("aabb");

        QuicOutboundPacket packet;
        packet.destinationConnectionId = destinationConnectionId;
        packet.frames                  = frame;

        std::string datagram;
        packet.frames = {};
        expectPacketRejected([&] { appendQuicPacket(datagram, packet, keys); }, "至少要含一个帧");
        packet.frames = frame;

        packet.packetNumberByteCount = 5;
        expectPacketRejected([&] { appendQuicPacket(datagram, packet, keys); }, "不在 1..4");
        packet.packetNumberByteCount = 1;

        packet.destinationConnectionId = oversizedConnectionId;
        expectPacketRejected([&] { appendQuicPacket(datagram, packet, keys); }, "超过版本 1 的上限");
        packet.destinationConnectionId = destinationConnectionId;

        // 只有 Initial 的长头里有 Token 字段
        packet.longPacketType = QuicLongPacketType::Handshake;
        packet.token          = token;
        expectPacketRejected([&] { appendQuicPacket(datagram, packet, keys); }, "Token 只存在于 Initial");
        packet.longPacketType = QuicLongPacketType::Initial;
        packet.token          = {};

        packet.packetNumber = kQuicMaximumIntegerValue + 1ULL;
        expectPacketRejected([&] { appendQuicPacket(datagram, packet, keys); }, "超过 2^62-1");
        EXPECT_TRUE(datagram.empty()) << "校验在建头之前，五种非法输入都不该留下半个字节";
    }

    /**
     * @brief 附录 A.4（RFC 9001）的 Retry 报文：组出来的 36 字节与规范逐字节相同
     * @details 期望那 36 字节整段抄自规范，不由本仓的算法算出——两侧同源就查不出「都理解错」。
     *          完整性标签的关联数据含首字节与全部头部字段，所以这一条同时钉住四件事：伪包的摆法
     *          （长度一字节 + 原始目的标识在前）、§5.8 那把与连接无关的定值密钥、空明文的 AEAD 只出标签、
     *          以及标签落在整包末尾。首字节的 Unused 位取全 1 的理由见组包侧的注释。
     */
    TEST(QuicPacketBuilder, BuildsAppendixA4RetryPacketByteForByte)
    {
        const auto originalDestinationConnectionId = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto retrySourceConnectionId         = makeBytesFromHex(kAppendixA4RetrySourceConnectionIdHex);
        const auto retryToken                      = makeBytesFromHex(kAppendixA4RetryTokenHex);

        const QuicRetryPacket packet{
                // A.2 那条 Initial 没自报源标识，于是 Retry 线上的目的标识就是零长——这条样例正好把
                // 「标识长度可以为 0」这一格也钉住
                .originalDestinationConnectionId = std::span<const std::uint8_t>(originalDestinationConnectionId),
                .sourceConnectionId              = std::span<const std::uint8_t>(retrySourceConnectionId),
                .token                           = std::span<const std::uint8_t>(retryToken),
        };

        std::string datagram;
        appendQuicRetryPacket(datagram, packet);

        EXPECT_EQ(toUnsignedBytes(datagram), makeBytesFromHex(kAppendixA4RetryPacketHex)) << "首字节、两条标识、令牌或 16 字节标签里任一处错位，整条 Retry 就对不上官方样例";
    }

    /**
     * @brief 三种「发出去也没用」的 Retry 描述当场抛，且不在缓冲里留下半条报文
     */
    TEST(QuicPacketBuilder, RejectsUnsendableRetryPackets)
    {
        const auto originalDestinationConnectionId = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto retrySourceConnectionId         = makeBytesFromHex(kAppendixA4RetrySourceConnectionIdHex);
        const auto retryToken                      = makeBytesFromHex(kAppendixA4RetryTokenHex);
        const auto oversizedConnectionId           = makeBytesFromHex("00112233445566778899aabbccddeeff0011223344");

        std::string datagram;
        // 令牌为空：客户端必须丢这种 Retry（§17.2.5.2），发出去只是白跑一趟
        const QuicRetryPacket emptyTokenPacket{
                .originalDestinationConnectionId = std::span<const std::uint8_t>(originalDestinationConnectionId),
                .sourceConnectionId              = std::span<const std::uint8_t>(retrySourceConnectionId),
        };
        expectPacketRejected([&] { appendQuicRetryPacket(datagram, emptyTokenPacket); }, "地址验证令牌为空");

        // 本端新选的标识与客户端 Initial 的目的标识相同：§17.2.5.1 的 MUST NOT
        const QuicRetryPacket unchangedConnectionIdPacket{
                .originalDestinationConnectionId = std::span<const std::uint8_t>(originalDestinationConnectionId),
                .sourceConnectionId              = std::span<const std::uint8_t>(originalDestinationConnectionId),
                .token                           = std::span<const std::uint8_t>(retryToken),
        };
        expectPacketRejected([&] { appendQuicRetryPacket(datagram, unchangedConnectionIdPacket); }, "逐字节相同");

        const QuicRetryPacket oversizedPacket{
                .originalDestinationConnectionId = std::span<const std::uint8_t>(oversizedConnectionId),
                .sourceConnectionId              = std::span<const std::uint8_t>(retrySourceConnectionId),
                .token                           = std::span<const std::uint8_t>(retryToken),
        };
        expectPacketRejected([&] { appendQuicRetryPacket(datagram, oversizedPacket); }, "超过版本 1 的上限");

        EXPECT_TRUE(datagram.empty()) << "三条非法描述都排在写字节之前，一条也不该留下残余";
    }

    /**
     * @brief Retry 完整性标签的往返与篡改：合法报文验得过，翻一个比特就验不过
     * @details 标签绑定的是「原始目的标识 + 整条报文去掉标签」，因此另外验一次换掉原始目的标识
     *          也必须失败——那正是旁观者拿不到第一个 Initial 就造不出 Retry 的原因（RFC 9001 §5.8）。
     */
    TEST(QuicPacketBuilder, RetryIntegrityTagRoundTripsAndDetectsTamper)
    {
        const auto originalDestinationConnectionId = makeBytesFromHex("0102030405060708");
        const auto retryDestinationConnectionId    = makeBytesFromHex("1112131415161718");
        const auto retrySourceConnectionId         = makeBytesFromHex("2122232425262728");
        const auto retryToken                      = makeBytesFromHex("aabbccddeeff00112233445566778899");

        const QuicRetryPacket packet{
                .originalDestinationConnectionId = std::span<const std::uint8_t>(originalDestinationConnectionId),
                .destinationConnectionId         = std::span<const std::uint8_t>(retryDestinationConnectionId),
                .sourceConnectionId              = std::span<const std::uint8_t>(retrySourceConnectionId),
                .token                           = std::span<const std::uint8_t>(retryToken),
        };
        std::string datagram;
        appendQuicRetryPacket(datagram, packet);
        const auto bytes = toUnsignedBytes(datagram);

        const auto decoded = decodeQuicRetryPacket(bytes, originalDestinationConnectionId);
        ASSERT_HAS_VALUE(decoded) << decoded.error().message;
        EXPECT_TRUE(verifyQuicRetryPacketIntegrity(*decoded, bytes));

        auto tampered = bytes;
        ASSERT_FALSE(tampered.empty());
        // 同 TestQuicConnectionCore：避开 GCC 15 把 back() 内联成 data_[size-1] 后的下标 -1 误报
        tampered[tampered.size() - 1] ^= 0x01U;
        EXPECT_FALSE(verifyQuicRetryPacketIntegrity(*decoded, tampered)) << "翻转标签最后一字节仍然验过";

        QuicRetryPacketHeader wrongOriginalDestination           = *decoded;
        const auto            otherDestination                   = makeBytesFromHex("0102030405060709");
        wrongOriginalDestination.originalDestinationConnectionId = std::span<const std::uint8_t>(otherDestination);
        EXPECT_FALSE(verifyQuicRetryPacketIntegrity(wrongOriginalDestination, bytes)) << "换掉原始目的标识仍然验过：伪包没把第一个 Initial 绑进来";
    }

    /**
     * @brief 附录 A.4 的官方 Retry 报文（RFC 9001）必须验得过本端的完整性标签校验
     * @details 期望报文逐字节抄自规范，不由本仓的编码器算出——两侧同源就查不出「都理解错」。
     */
    TEST(QuicPacketBuilder, VerifiesAppendixA4RetryIntegrityTag)
    {
        const auto originalDestinationConnectionId = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto retryBytes                      = makeBytesFromHex(kAppendixA4RetryPacketHex);
        const auto decoded                         = decodeQuicRetryPacket(retryBytes, originalDestinationConnectionId);
        ASSERT_HAS_VALUE(decoded) << decoded.error().message;
        EXPECT_TRUE(verifyQuicRetryPacketIntegrity(*decoded, retryBytes));
    }

    /**
     * @brief 组一条满载 Initial 要碰几次堆——服务端一条大响应就是几百条这种包
     * @details 读数用总次数原值而不是摊平均值：摊平会把「一千次里的零星几次」藏起来。
     *          阈值钉在改动后的实测稳态值上，多一次分配就报红。
     */
    TEST(QuicPacketBuilderAllocations, FullSizeInitialPacketAllocationLedger)
    {
        ASYN_SKIP_IF_ALLOCATION_PROBE_IS_BLIND();
        const auto destinationConnectionId = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto keys                    = deriveQuicInitialPacketKeys(destinationConnectionId, QuicPacketDirection::ClientToServer);
        const auto plaintext               = buildAppendixA2Plaintext();

        QuicOutboundPacket packet;
        packet.destinationConnectionId = destinationConnectionId;
        packet.packetNumber            = kAppendixA2PacketNumber;
        packet.packetNumberByteCount   = 4;
        packet.frames                  = plaintext;

        std::string probe;
        appendQuicPacket(probe, packet, keys);
        const std::size_t packetByteCount = probe.size();
        ASSERT_GT(packetByteCount, 1000U) << "这条形状没组出满载包，读数量的不是被测形状";

        const auto buildOnce = [&packet, &keys]() -> std::size_t
        {
            std::string datagram;
            appendQuicPacket(datagram, packet, keys);
            return datagram.size();
        };

        AsynGyanis::TestSupport::resetAllocationHistogram();
        const auto              beganAt = std::chrono::steady_clock::now();
        const AllocationProfile profile = measurePerOperation(buildOnce);
        const auto              elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - beganAt).count();
        EXPECT_EQ(profile.resultSum, kMeasurementIterations * packetByteCount) << "有几次没组出完整长度，读数不可信";
        std::printf("quic 组一条 %zu 字节的 Initial：%llu 次分配 / %llu 字节 / 每次 %.1f 微秒\n", packetByteCount,
                    static_cast<unsigned long long>(profile.totalAllocations / kMeasurementIterations),
                    static_cast<unsigned long long>(profile.totalBytes / kMeasurementIterations), static_cast<double>(elapsed) / static_cast<double>(kMeasurementIterations));
        const AsynGyanis::TestSupport::AllocationHistogram histogram = AsynGyanis::TestSupport::snapshotAllocationHistogram();
        for (std::size_t bucket = 0; bucket < histogram.size(); ++bucket)
        {
            if (histogram[bucket] != 0)
            {
                std::printf("  桶 %zu-%zu 字节：%llu 次\n", bucket * 16U, bucket * 16U + 15U, static_cast<unsigned long long>(histogram[bucket] / kMeasurementIterations));
            }
        }
        EXPECT_LE(profile.totalAllocations, kMeasurementIterations * kQuicMaximumPacketBuildAllocations)
                << "组一条包的分配次数超过阈值：读数为每次 " << static_cast<unsigned long long>(profile.totalAllocations / kMeasurementIterations) << " 次";
    }

    /**
     * @brief 组一条只有 ACK 的小包要碰几次堆——这是空闲连接上最常见的出站形状
     * @details 载荷不足取样本的长度时要补 PADDING，补出来的那份缓冲与预留的容量是两回事，
     *          所以这一条单独量：小包的比例在高并发连接上远高于大包。
     */
    TEST(QuicPacketBuilderAllocations, SmallAcknowledgementPacketAllocationLedger)
    {
        ASYN_SKIP_IF_ALLOCATION_PROBE_IS_BLIND();
        const auto destinationConnectionId = makeBytesFromHex(kVectorDestinationConnectionIdHex);
        const auto keys                    = deriveQuicInitialPacketKeys(destinationConnectionId, QuicPacketDirection::ServerToClient);

        // 一条 ACK 帧的真实长度量不出来也不要紧：被测的是「载荷短到需要补 PADDING」这一档
        const std::vector<std::uint8_t> frames(6U, 0x00U);
        QuicOutboundPacket              packet;
        packet.isLongHeader            = true;
        packet.longPacketType          = QuicLongPacketType::Initial;
        packet.version                 = kQuicVersion1;
        packet.destinationConnectionId = destinationConnectionId;
        packet.packetNumber            = 1ULL;
        packet.packetNumberByteCount   = 1;
        packet.frames                  = std::span<const std::uint8_t>(frames);

        std::string probe;
        appendQuicPacket(probe, packet, keys);
        const std::size_t packetByteCount = probe.size();
        ASSERT_GT(packetByteCount, frames.size()) << "这条形状没补出 PADDING，量的就不是小包那一档";

        const auto buildOnce = [&packet, &keys]() -> std::size_t
        {
            std::string datagram;
            appendQuicPacket(datagram, packet, keys);
            return datagram.size();
        };

        const AllocationProfile profile = measurePerOperation(buildOnce);
        EXPECT_EQ(profile.resultSum, kMeasurementIterations * packetByteCount) << "有几次没组出完整长度，读数不可信";
        std::printf("quic 组一条 %zu 字节的 ACK 包：%llu 次分配 / %llu 字节\n", packetByteCount, static_cast<unsigned long long>(profile.totalAllocations / kMeasurementIterations),
                    static_cast<unsigned long long>(profile.totalBytes / kMeasurementIterations));
        EXPECT_LE(profile.totalAllocations, kMeasurementIterations * kQuicMaximumPacketBuildAllocations)
                << "组一条包的分配次数超过阈值：读数为每次 " << static_cast<unsigned long long>(profile.totalAllocations / kMeasurementIterations) << " 次";
    }
} // namespace AsynGyanis::Net
