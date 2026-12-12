/**
 * @file OcspTestSupport.h
 * @brief OCSP 装订测试材料：生成 CA 签发的叶证书与匹配响应，并把响应装到服务端上下文
 * @author Gyanis
 * @date 2026-10-28
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 装订用例需要一张非自签的叶证书与一份 CertID 对得上的 OCSP 响应：自签叶证书会被
 *          OpenSSL 3.x 直接跳过装订，随手拼的响应则过不了客户端校验。本头以仓库夹具
 *          test_cert.pem / test_key.pem 为签发者，在运行期造出这两样材料，供 QUIC 与 Redis
 *          两边的用例共用；所有函数都是头文件内的 inline 定义，不引入额外的构建目标。
 */

#pragma once

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef TEST_FIXTURES_DIR
#error "OcspTestSupport.h 依赖 TEST_FIXTURES_DIR：包含本头的测试目标必须由 CMake 定义仓库夹具目录"
#endif

namespace AsynGyanis::TestSupport
{
    namespace OcspDetail
    {
        /// X509 的 RAII 释放器
        using CertificatePointer = std::unique_ptr<X509, decltype(&X509_free)>;

        /// EVP_PKEY 的 RAII 释放器
        using PrivateKeyPointer = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

        /// BIO 的 RAII 释放器
        using BioPointer = std::unique_ptr<BIO, decltype(&BIO_free)>;

        /// OCSP_BASICRESP 的 RAII 释放器
        using BasicResponsePointer = std::unique_ptr<OCSP_BASICRESP, decltype(&OCSP_BASICRESP_free)>;

        /// OCSP_CERTID 的 RAII 释放器
        using CertificateIdPointer = std::unique_ptr<OCSP_CERTID, decltype(&OCSP_CERTID_free)>;

        /// OCSP_RESPONSE 的 RAII 释放器
        using ResponsePointer = std::unique_ptr<OCSP_RESPONSE, decltype(&OCSP_RESPONSE_free)>;

        /// ASN1_TIME 的 RAII 释放器
        using TimePointer = std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)>;

        /// 临时文件序号：并行用例的路径唯一性靠时间戳、线程号与它三者合起来保证
        inline std::atomic<unsigned> g_temporaryFileSequence{0};

        /**
         * @brief 取 OpenSSL 错误栈最靠外一条的原因文本
         * @return std::string 错误描述；错误栈为空时返回空串
         */
        inline std::string lastOpenSslErrorText()
        {
            const unsigned long queueEntry = ERR_peek_last_error();
            if (queueEntry == 0)
            {
                return {};
            }
            char buffer[256];
            ERR_error_string_n(queueEntry, buffer, sizeof(buffer));
            return std::string(buffer);
        }

        /**
         * @brief 生成一个临时文件路径
         * @param tag 用途标签，便于在临时目录里辨认
         * @param extension 文件扩展名（含点）
         * @return std::filesystem::path 唯一的文件路径
         */
        inline std::filesystem::path makeUniqueTemporaryPath(const std::string_view tag, const std::string_view extension)
        {
            const auto            ticks      = std::chrono::steady_clock::now().time_since_epoch().count();
            const auto            threadHash = std::hash<std::thread::id>{}(std::this_thread::get_id());
            const unsigned        sequence   = g_temporaryFileSequence.fetch_add(1);
            std::filesystem::path path       = std::filesystem::temp_directory_path() /
                                               ("asyngyanis_" + std::string(tag) + "_" + std::to_string(ticks) + "_" + std::to_string(threadHash) + "_" + std::to_string(sequence));
            path += extension;
            return path;
        }

        /**
         * @brief 用 PEM 文件读出证书
         * @param file 证书文件
         * @return CertificatePointer 证书；读失败时为空
         */
        inline CertificatePointer loadCertificate(const std::filesystem::path &file)
        {
            BioPointer stream(BIO_new_file(file.string().c_str(), "rb"), &BIO_free);
            if (!stream)
            {
                return {nullptr, &X509_free};
            }
            return {PEM_read_bio_X509(stream.get(), nullptr, nullptr, nullptr), &X509_free};
        }

        /**
         * @brief 用 PEM 文件读出私钥
         * @param file 私钥文件
         * @return PrivateKeyPointer 私钥；读失败时为空
         */
        inline PrivateKeyPointer loadPrivateKey(const std::filesystem::path &file)
        {
            BioPointer stream(BIO_new_file(file.string().c_str(), "rb"), &BIO_free);
            if (!stream)
            {
                return {nullptr, &EVP_PKEY_free};
            }
            return {PEM_read_bio_PrivateKey(stream.get(), nullptr, nullptr, nullptr), &EVP_PKEY_free};
        }

        /**
         * @brief 把字节串写进文件（二进制，覆盖已有内容）
         * @param file 目标文件
         * @param bytes 文件内容
         * @return bool 写成功
         */
        inline bool writeBytes(const std::filesystem::path &file, const std::string &bytes)
        {
            std::ofstream stream(file, std::ios::out | std::ios::binary | std::ios::trunc);
            if (!stream)
            {
                return false;
            }
            stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            return static_cast<bool>(stream);
        }

        /**
         * @brief 造一张由夹具证书签发的叶证书并写成 PEM
         * @details 复用夹具私钥作叶证书公钥，subject 换成叶名字，issuer 指向夹具证书：
         *          这样得到的证书 subject 与 issuer 不同，OpenSSL 不会跳过装订。
         * @param outputFile 叶证书输出路径
         * @param issuerCertificate 签发者证书
         * @param issuerKey 签发者私钥
         * @param tag 序列号的哈希来源
         * @return bool 写成功
         */
        inline bool writeLeafCertificate(const std::filesystem::path &outputFile, X509 &issuerCertificate, EVP_PKEY &issuerKey, const std::string_view tag)
        {
            CertificatePointer leaf(X509_new(), &X509_free);
            if (!leaf)
            {
                return false;
            }

            // 版本号 2 对应 X.509 v3（OpenSSL 的版本号从 0 起算）
            if (X509_set_version(leaf.get(), 2) != 1)
            {
                return false;
            }
            long serialNumber = static_cast<long>(std::hash<std::string_view>{}(tag) & 0x7FFFFFFFU);
            if (serialNumber == 0)
            {
                serialNumber = 1;
            }
            if (ASN1_INTEGER_set(X509_get_serialNumber(leaf.get()), serialNumber) != 1)
            {
                return false;
            }
            if (X509_gmtime_adj(X509_getm_notBefore(leaf.get()), 0) == nullptr || X509_gmtime_adj(X509_getm_notAfter(leaf.get()), 24L * 60L * 60L) == nullptr)
            {
                return false;
            }
            if (X509_set_pubkey(leaf.get(), &issuerKey) != 1)
            {
                return false;
            }

            X509_NAME *const    subjectName  = X509_get_subject_name(leaf.get());
            const unsigned char commonName[] = "asyngyanis-ocsp-leaf";
            if (X509_NAME_add_entry_by_txt(subjectName, "CN", MBSTRING_ASC, commonName, -1, -1, 0) != 1)
            {
                return false;
            }
            if (X509_set_issuer_name(leaf.get(), X509_get_subject_name(&issuerCertificate)) != 1)
            {
                return false;
            }

            // SAN 与 CN 同名：按主机名校验的客户端在 SAN 存在时只看 SAN
            X509V3_CTX extensionContext;
            X509V3_set_ctx_nodb(&extensionContext);
            X509V3_set_ctx(&extensionContext, &issuerCertificate, leaf.get(), nullptr, nullptr, 0);
            X509_EXTENSION *const subjectAlternativeName = X509V3_EXT_conf_nid(nullptr, &extensionContext, NID_subject_alt_name, "DNS:asyngyanis-ocsp-leaf");
            if (subjectAlternativeName == nullptr)
            {
                return false;
            }
            const int extensionAdded = X509_add_ext(leaf.get(), subjectAlternativeName, -1);
            X509_EXTENSION_free(subjectAlternativeName);
            if (extensionAdded != 1)
            {
                return false;
            }

            if (X509_sign(leaf.get(), &issuerKey, EVP_sha256()) == 0)
            {
                return false;
            }

            BioPointer stream(BIO_new_file(outputFile.string().c_str(), "wb"), &BIO_free);
            if (!stream)
            {
                return false;
            }
            return PEM_write_bio_X509(stream.get(), leaf.get()) == 1;
        }

        /**
         * @brief 造一份与给定叶证书匹配的 OCSP 响应（DER 字节）
         * @details CertID 按 SHA-256 计算，与客户端校验时「按响应声明的摘要算法重算」的口径一致；
         *          响应由签发者签名，结构与真实 responder 产出的相同。
         * @param leafCertificate 叶证书
         * @param issuerCertificate 签发者证书
         * @param issuerKey 签发者私钥
         * @param certificateStatus 叶证书状态（GOOD 或 REVOKED）
         * @return std::string DER 字节；任一步失败返回空串
         */
        inline std::string makeMatchingOcspResponseDer(X509 &leafCertificate, X509 &issuerCertificate, EVP_PKEY &issuerKey, const int certificateStatus)
        {
            BasicResponsePointer basic(OCSP_BASICRESP_new(), &OCSP_BASICRESP_free);
            CertificateIdPointer certificateId(OCSP_cert_to_id(EVP_sha256(), &leafCertificate, &issuerCertificate), &OCSP_CERTID_free);
            TimePointer          thisUpdate(ASN1_TIME_set(nullptr, std::time(nullptr)), &ASN1_TIME_free);
            TimePointer          nextUpdate(ASN1_TIME_adj(nullptr, std::time(nullptr), 0, 3600), &ASN1_TIME_free);
            if (!basic || !certificateId || !thisUpdate || !nextUpdate)
            {
                return {};
            }

            // 吊销状态必须带撤销时间，GOOD 状态则不允许带：OCSP_basic_add1_status 按状态校验这一项
            ASN1_TIME *const revocationTime = certificateStatus == V_OCSP_CERTSTATUS_REVOKED ? thisUpdate.get() : nullptr;
            if (OCSP_basic_add1_status(basic.get(), certificateId.get(), certificateStatus, 0, revocationTime, thisUpdate.get(), nextUpdate.get()) == nullptr)
            {
                return {};
            }
            if (OCSP_basic_sign(basic.get(), &issuerCertificate, &issuerKey, EVP_sha256(), nullptr, 0) != 1)
            {
                return {};
            }

            // OCSP_response_create 会把 basic 打包复制进响应，basic 的所有权仍在调用方
            ResponsePointer response(OCSP_response_create(OCSP_RESPONSE_STATUS_SUCCESSFUL, basic.get()), &OCSP_RESPONSE_free);
            if (!response)
            {
                return {};
            }

            unsigned char *der       = nullptr;
            const int      derLength = i2d_OCSP_RESPONSE(response.get(), &der);
            if (derLength <= 0 || der == nullptr)
            {
                return {};
            }
            std::string bytes(reinterpret_cast<const char *>(der), static_cast<std::size_t>(derLength));
            OPENSSL_free(der);
            return bytes;
        }

        /**
         * @brief 取装订响应在 SSL_CTX 上的 ex_data 槽位号，首次调用时登记释放器
         * @return int 槽位号；OpenSSL 分配新槽位失败时返回负值，调用方据此放弃装订
         * @note 释放器按槽位销毁挂上去的 std::string，因此放进槽位的指针必须是用 new 分配的
         *       std::string。槽位号在进程内只登记一次（函数内静态量），重复调用拿到同一个槽位。
         */
        inline int stapledResponseExDataIndex()
        {
            static const int index = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr,
                                                              [](void *, void *pointer, CRYPTO_EX_DATA *, int, long, void *) { delete static_cast<std::string *>(pointer); });
            return index;
        }

        /**
         * @brief OCSP 装订回调：客户端请求 status_request 时把本上下文带的响应交给 OpenSSL
         * @details 与 Core::TlsContext 的服务端装订回调同一形状：把 DER 解析成 OCSP_RESPONSE
         *          对象栈再交给 SSL；解析失败按「无响应」处理。
         * @param ssl 当前握手对象
         * @note 第二个形参是 OpenSSL 回传给回调的上下文指针，本回调不用它，因此没有具名
         * @return int SSL_TLSEXT_ERR_OK 已装订；SSL_TLSEXT_ERR_NOACK 无响应可装订
         */
        inline int stapleOcspResponse(SSL *ssl, void *)
        {
            SSL_CTX *const context = SSL_get_SSL_CTX(ssl);
            if (context == nullptr)
            {
                return SSL_TLSEXT_ERR_NOACK;
            }

            const int index = stapledResponseExDataIndex();
            if (index < 0)
            {
                return SSL_TLSEXT_ERR_NOACK;
            }
            const auto *const holder = static_cast<const std::string *>(SSL_CTX_get_ex_data(context, index));
            if (holder == nullptr || holder->empty())
            {
                return SSL_TLSEXT_ERR_NOACK;
            }

            // 握手取装订读的是本 SSL 上的 OCSP_RESPONSE 对象栈（resp_ex），所以这里把 DER 解析成
            // 对象再放进去，与生产端 TlsContext 的装订回调同一形状；解析失败按「无响应」处理
            const unsigned char *cursor   = reinterpret_cast<const unsigned char *>(holder->data());
            OCSP_RESPONSE       *response = d2i_OCSP_RESPONSE(nullptr, &cursor, static_cast<long>(holder->size()));
            if (response == nullptr)
            {
                ERR_clear_error();
                return SSL_TLSEXT_ERR_NOACK;
            }

            STACK_OF(OCSP_RESPONSE) *responses = sk_OCSP_RESPONSE_new_null();
            if (responses == nullptr || sk_OCSP_RESPONSE_push(responses, response) == 0)
            {
                OCSP_RESPONSE_free(response);
                sk_OCSP_RESPONSE_free(responses);
                ERR_clear_error();
                return SSL_TLSEXT_ERR_NOACK;
            }

            // set0 语义：SSL 接管整个对象栈（替换时连旧栈一起释放），此后不要再引用 responses
            SSL_set0_tlsext_status_ocsp_resp_ex(ssl, responses);
            return SSL_TLSEXT_ERR_OK;
        }
    } // namespace OcspDetail

    /**
     * @brief 一套 OCSP 装订测试材料：CA 签发的叶证书与与之匹配的 OCSP 响应
     * @details 临时文件由析构函数删除；签发者与私钥指向仓库夹具，删除动作不会碰它们。
     *          禁拷贝、允许移动：拷贝会让两份材料各自尝试删除同一批文件。
     */
    struct OcspStaplingMaterial
    {
        std::filesystem::path leafCertificatePath;   ///< 叶证书 PEM（非自签），由本对象删除
        std::filesystem::path leafPrivateKeyPath;    ///< 与叶证书配对的私钥；复用夹具私钥，不由本对象删除
        std::filesystem::path issuerCertificatePath; ///< 签发者证书；指向仓库夹具，不由本对象删除
        std::string           responseDer;           ///< 与叶证书匹配的 OCSP 响应 DER 字节
        std::filesystem::path responsePath;          ///< 上述响应的 DER 文件，由本对象删除

        OcspStaplingMaterial()                                        = default;
        OcspStaplingMaterial(const OcspStaplingMaterial &)            = delete;
        OcspStaplingMaterial &operator=(const OcspStaplingMaterial &) = delete;

        /**
         * @brief 接管另一份材料的字段与临时文件清单
         * @param other 被移动的材料；移动后不再删除任何文件
         */
        OcspStaplingMaterial(OcspStaplingMaterial &&other) noexcept;

        /**
         * @brief 先删除本对象名下的临时文件，再接管另一份材料
         * @param other 被移动的材料；移动后不再删除任何文件
         * @return OcspStaplingMaterial & 本对象
         */
        OcspStaplingMaterial &operator=(OcspStaplingMaterial &&other) noexcept;

        /// 删除本对象创建的临时文件
        ~OcspStaplingMaterial();

    private:
        friend std::optional<OcspStaplingMaterial> makeOcspStaplingMaterial(std::string_view tag, int status);

        /// 本对象创建并负责删除的临时文件
        std::vector<std::filesystem::path> m_temporaryFiles{};

        /// 删除临时文件；忽略不存在的文件与其它错误（析构中无处置对象）
        void removeTemporaryFiles() noexcept;
    };

    inline OcspStaplingMaterial::OcspStaplingMaterial(OcspStaplingMaterial &&other) noexcept :
        leafCertificatePath(std::move(other.leafCertificatePath)), leafPrivateKeyPath(std::move(other.leafPrivateKeyPath)),
        issuerCertificatePath(std::move(other.issuerCertificatePath)), responseDer(std::move(other.responseDer)), responsePath(std::move(other.responsePath)),
        m_temporaryFiles(std::move(other.m_temporaryFiles))
    {
        other.m_temporaryFiles.clear();
    }

    inline OcspStaplingMaterial &OcspStaplingMaterial::operator=(OcspStaplingMaterial &&other) noexcept
    {
        if (this != &other)
        {
            removeTemporaryFiles();
            leafCertificatePath   = std::move(other.leafCertificatePath);
            leafPrivateKeyPath    = std::move(other.leafPrivateKeyPath);
            issuerCertificatePath = std::move(other.issuerCertificatePath);
            responseDer           = std::move(other.responseDer);
            responsePath          = std::move(other.responsePath);
            m_temporaryFiles      = std::move(other.m_temporaryFiles);
            other.m_temporaryFiles.clear();
        }
        return *this;
    }

    inline OcspStaplingMaterial::~OcspStaplingMaterial()
    {
        removeTemporaryFiles();
    }

    inline void OcspStaplingMaterial::removeTemporaryFiles() noexcept
    {
        for (const std::filesystem::path &file: m_temporaryFiles)
        {
            std::error_code errorCode;
            std::filesystem::remove(file, errorCode);
        }
        m_temporaryFiles.clear();
    }

    /**
     * @brief 造一套 OCSP 装订材料（叶证书 + 与之匹配的响应文件）
     * @param tag 临时文件用途标签，同时用于派生叶证书序列号
     * @param status 响应里的叶证书状态（GOOD 或 REVOKED）
     * @return std::optional<OcspStaplingMaterial> 材料；任一 OpenSSL 调用失败时为空
     */
    inline std::optional<OcspStaplingMaterial> makeOcspStaplingMaterial(const std::string_view tag, const int status = V_OCSP_CERTSTATUS_GOOD)
    {
        const std::filesystem::path issuerCertificatePath = std::filesystem::path(TEST_FIXTURES_DIR) / "test_cert.pem";
        const std::filesystem::path issuerKeyPath         = std::filesystem::path(TEST_FIXTURES_DIR) / "test_key.pem";

        const OcspDetail::CertificatePointer issuerCertificate = OcspDetail::loadCertificate(issuerCertificatePath);
        const OcspDetail::PrivateKeyPointer  issuerKey         = OcspDetail::loadPrivateKey(issuerKeyPath);
        if (!issuerCertificate || !issuerKey)
        {
            return std::nullopt;
        }

        OcspStaplingMaterial material;
        material.issuerCertificatePath = issuerCertificatePath;
        material.leafPrivateKeyPath    = issuerKeyPath;
        try
        {
            material.leafCertificatePath = OcspDetail::makeUniqueTemporaryPath(tag, ".pem");
        } catch (const std::filesystem::filesystem_error &)
        {
            return std::nullopt;
        }
        material.m_temporaryFiles.push_back(material.leafCertificatePath);

        if (!OcspDetail::writeLeafCertificate(material.leafCertificatePath, *issuerCertificate, *issuerKey, tag))
        {
            return std::nullopt;
        }

        const OcspDetail::CertificatePointer leafCertificate = OcspDetail::loadCertificate(material.leafCertificatePath);
        if (!leafCertificate)
        {
            return std::nullopt;
        }

        material.responseDer = OcspDetail::makeMatchingOcspResponseDer(*leafCertificate, *issuerCertificate, *issuerKey, status);
        if (material.responseDer.empty())
        {
            return std::nullopt;
        }

        try
        {
            material.responsePath = OcspDetail::makeUniqueTemporaryPath(tag, ".der");
        } catch (const std::filesystem::filesystem_error &)
        {
            return std::nullopt;
        }
        material.m_temporaryFiles.push_back(material.responsePath);

        if (!OcspDetail::writeBytes(material.responsePath, material.responseDer))
        {
            return std::nullopt;
        }
        return material;
    }

    /**
     * @brief 把 OCSP 响应挂到服务端上下文，供客户端请求状态时装订
     * @param context 服务端 SSL_CTX
     * @param responseDer 响应 DER 字节
     * @return bool 登记成功；上下文为空、响应为空或回调登记失败时为 false
     */
    inline bool installStapledResponse(SSL_CTX *context, const std::string &responseDer)
    {
        if (context == nullptr || responseDer.empty())
        {
            return false;
        }

        const int index = OcspDetail::stapledResponseExDataIndex();
        if (index < 0)
        {
            return false;
        }

        auto *const existing = static_cast<std::string *>(SSL_CTX_get_ex_data(context, index));
        if (existing != nullptr)
        {
            *existing = responseDer;
        } else
        {
            auto *const holder = new (std::nothrow) std::string(responseDer);
            if (holder == nullptr)
            {
                return false;
            }
            if (SSL_CTX_set_ex_data(context, index, holder) != 1)
            {
                delete holder;
                return false;
            }
        }
        return SSL_CTX_set_tlsext_status_cb(context, OcspDetail::stapleOcspResponse) == 1;
    }

    /**
     * @brief 打开客户端对端证书校验并装入签发者
     * @details 装订校验要求握手时已经验过对端链：没有 SSL_VERIFY_PEER 与信任库，
     *          SSL_get0_verified_chain 拿不到叶证书与签发者。
     * @param context 客户端 SSL_CTX
     * @param issuerPath 签发者证书文件
     * @throws std::runtime_error 上下文为空或信任库装载失败
     */
    inline void enableClientVerification(SSL_CTX *context, const std::filesystem::path &issuerPath)
    {
        if (context == nullptr)
        {
            throw std::runtime_error("开启客户端对端校验失败：SSL_CTX 为空");
        }
        SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);
        ERR_clear_error();
        if (SSL_CTX_load_verify_locations(context, issuerPath.string().c_str(), nullptr) != 1)
        {
            throw std::runtime_error("开启客户端对端校验失败：装载签发者证书「" + issuerPath.string() + "」出错（OpenSSL 报：" + OcspDetail::lastOpenSslErrorText() + "）");
        }
    }
} // namespace AsynGyanis::TestSupport
