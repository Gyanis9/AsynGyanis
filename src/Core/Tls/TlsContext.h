/**
 * @file TlsContext.h
 * @brief SSL_CTX RAII 包装器 — 管理 TLS 服务端上下文及每个连接的 SSL 对象创建
 * @author Gyanis
 * @date 2026-09-13
 * @version 1.0.0
 * @copyright Copyright (c) 2026
 */
#pragma once

#include "AsynGyanisExport.h"

#include "Core/Tls/TlsPolicy.h"

#include <openssl/types.h>

#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace AsynGyanis::Core
{
    /**
     * @brief SSL_CTX 的 RAII 包装器，管理 TLS 服务端上下文和每个连接的 SSL 对象创建
     * @details 存在的理由是「加固配置只写一处」：套件、曲线、安全等级、ALPN 偏好都在这一个构造里定下，
     *          服务端、QUIC 与出站客户端都从这里取上下文，改一处就三边一致。代价是所有连接共享同一份
     *          配置——想给某条连接换套件就得整台重建上下文，而那会连带丢掉会话票据。
     *          两级持有关系要分清：本对象持有「默认上下文」，SNI 站点各自另有一份，两者生命周期独立，
     *          后者挂在 ex_data 里随 SSL_CTX 走，因此本对象析构不会抽掉握手中正在用的站点上下文。
     * @note 构造即完成安全加固：最低 TLS 1.2、关闭压缩、安全等级 2、显式排除弱套件，
     *       ALPN 只从客户端提供过的名字里挑（偏好 h2）
     * @note 非 Windows 平台在构造时忽略 SIGPIPE：OpenSSL 的内部写入不走 MSG_NOSIGNAL，
     *       对端已关闭时（握手失败发 alert、SSL_shutdown 发 close_notify）默认会打死进程，
     *       忽略后写失败以 EPIPE 返回，走既有错误路径
     * @note 配置挂在 SSL_CTX 上且被进程内所有连接共享：改动只影响之后创建的 SSL 对象，
     *       已建立的连接不受影响
     * @note 会话恢复按 OpenSSL 默认即开启；不装载票据密钥时每个上下文自己随机生成一份，
     *       于是跨进程/跨机不通用、reloadCertificate() 换代后旧票据也无法恢复（客户端退回全量握手）。
     *       要消除这两条就用 loadSessionTicketKeys() 让各进程装载同一份密钥文件
     * @note 证书换代不中断服务：reloadCertificate() 用同一套加固配置新建 SSL_CTX 整台换掉，
     *       已建立的连接仍绑在旧上下文上（OpenSSL 引用计数保证最后一个引用消失前不释放它）
     */
    class ASYN_CORE_API TlsContext
    {
    public:
        /**
         * @brief 上下文站在哪一侧
         * @details 两侧要设的东西不是一套：ALPN 选择回调与 OCSP 装订只在服务端有意义（客户端是
         *          提出 协议名与装订请求的一方），把它们装到客户端上下文上不会有报错，只会在
         *          对端看来莫名其妙——所以角色必须是显式的，不能靠「设了也不影响」混过去。
         */
        enum class Role
        {
            Server, ///< 服务端：对外提供身份，含 ALPN 选择与 OCSP 装订回调
            Client, ///< 出站客户端：只带加固与信任库，握手里程由调用方逐连接设（SNI、主机名）
        };

        /**
         * @brief 构造 TlsContext 对象并创建 SSL_CTX 实例
         * @details 有意不做显式的库初始化：OpenSSL 1.1 起会自动初始化，SSL_library_init()
         *          之类的旧接口不必也不该由库代码替使用者调用
         * @param policy TLS 策略；默认构造即本类既有档位（最低 TLS 1.2、安全等级 2、排除弱算法的
         *        套件列表、票据开启），因此老调用方（不带参数）行为逐字不变
         * @param role 本上下文站在哪一侧，见 Role 的说明
         * @throws CoreException 创建 SSL_CTX 失败（通常是内存不足），或策略里某一项被当前 OpenSSL
         *         拒绝（版本区间、套件列表、曲线、CA 信任库）。它派生自 Base::Exception，一条 catch 可兜住
         */
        explicit TlsContext(const TlsPolicy &policy = {}, Role role = Role::Server);

        /**
         * @brief 析构函数，释放 SSL_CTX 资源（内部调用 SSL_CTX_free）。
         */
        ~TlsContext();

        TlsContext(const TlsContext &) = delete;

        TlsContext &operator=(const TlsContext &) = delete;

        /**
         * @brief 加载服务器证书和私钥文件。
         * @param certificateFile 证书链文件路径（PEM 格式：首张为本机证书，其余逐张作为中间证书一并出示）
         * @param keyFile  私钥文件路径（PEM 格式）
         * @return 成功返回 true，失败返回 false（可通过 OpenSSL 错误栈获取日志）
         * @note 只放本机证书的单张文件同样合法；链里不需要包含根 CA（对端按本地信任库补最后一跳）
         */
        bool loadCertificate(const std::string &certificateFile, const std::string &keyFile) const;

        /**
         * @brief 为某个主机名登记一份证书，握手按 ClientHello 里的 server_name 选它（SNI，RFC 6066 §3）
         *
         * @details 一个端口服务多个 HTTPS 站点的最小要件：一份默认证书 + 若干按主名分配的证书。
         *          名字比对只看归一化后的字面值（折小写、去结尾根点），不做通配——通配站点这件事
         *          由证书自己负责（一张 `*.example.com` 的证书本来就覆盖全部子域，再拿 `*.example.com`
         *          当登记键只会多出一条永不需要的匹配规则）。名字没登记过、或客户端根本没带 SNI
         *          （TLS 1.3 之前老客户端、直连 IP 的探活）时用默认证书，与 nginx 的 default server 同形。
         *
         * @param hostName 该站点的主机名，大小写无关；`localhost` 这类名字照字面比对
         * @param certificateFile 证书链文件路径（PEM），与 loadCertificate() 同一套读法与配对校验
         * @param keyFile 私钥文件路径（PEM）
         * @return true 已登记（此后带这个名字的新连接出示这份证书）；false 表示证书或私钥读不出来、
         *         不是合法 PEM 或两者不配对，原因留在 OpenSSL 错误栈里，登记表一个字节都不动
         * @throws Base::InvalidArgumentException 名字去掉首尾空白后为空，或含 `*`、`:` 与内部空白：
         *         这些都不是一条可比对的 SNI 键，收下等于登记一条永不命中的规则，而它的表现是
         *         「那个域名莫名拿到默认证书」，比当场拒绝难查。角色不是 Role::Server 同样拒绝：
         *         客户端上下文没有「对外出示身份」这件事
         * @note 必须在任何 SSL 对象创建之前登记完（与 loadCertificate() 同一条时限）：SNI 回调装在
         *       主上下文上，登记表随上下文生死，握手中的连接看到的是它当时那份
         * @note OCSP 装订只对默认证书生效：响应是按上下文挂的（`loadOcspResponse()`），登记的站点不带
         *       响应时握手照常、只是不装订。给每个站点配一份响应需要一套「哪张证书配哪份响应」的记账，
         *       本类没做，别指望默认证书那份响应会被装订到别的站点的证书上——那是错的凭据
         * @note 热轮换同样覆盖登记的站点：reloadCertificate() 按登记时记下的路径重读每一对证书，
         *       任一份读不出来就整次换代失败、旧上下文继续服务（与默认证书、OCSP、票据密钥同一语义）
         * @see loadCertificate(), reloadCertificate()
         */
        bool loadCertificateForHost(const std::string &hostName, const std::string &certificateFile, const std::string &keyFile) const;

        /**
         * @brief 加载用于校验对端（客户端）证书的 CA 文件
         * @param caFile CA 文件路径（PEM，即客户端证书的签发者或其根）
         * @return 加载成功与否；false 时不做任何降级，原因留在 OpenSSL 错误栈里
         * @note 必须在任何 SSL 对象创建之前调用：信任库挂在 SSL_CTX 上，createSSL() 建好的
         *       SSL 不会看到本次变更；文件里可有多个证书（链搜索逐级找签发者）
         * @see setClientCertificateRequired()
         */
        bool loadClientCertificateAuthority(const std::string &caFile) const;

        /**
         * @brief 设置服务端是否要求客户端出示证书（mTLS）
         * @param required true 要求并校验客户端证书（不出示即终止握手，不退化成可选校验），
         *        false 关闭该校验
         * @throws CoreException 传 true 但此前从未成功加载过 CA：要求校验却没有 CA 会让每条
         *         连接都握手失败，属于配置错误，故当场拒绝
         * @note 必须在任何 SSL 对象创建之前调用：校验模式挂在 SSL_CTX 上，createSSL() 建好的
         *       SSL 不会看到本次变更
         * @see loadClientCertificateAuthority()
         */
        void setClientCertificateRequired(bool required) const;

        /**
         * @brief 设置对端证书的 SHA-256 指纹名单（在链验通之上再点名；空列表 = 清除名单）
         * @details mTLS 的默认信任是「CA 签的都对」：一个 CA 签了很多客户端时，任何一张被签的
         *          证书都能进来。本方法把信任收窄到点名的几张——判定用叶子证书的 SHA-256 指纹
         *          （64 位小写十六进制，`openssl x509 -noout -fingerprint -sha256 -in cert.pem` 取得），
         *          链校验照旧先跑：名单是加法不是替代。
         *          名单进策略（TlsPolicy::allowedPeerSha256Fingerprints），reloadCertificate() 换代时
         *          随之自动复现——续期不会把它悄悄丢掉。
         * @param sha256HexFingerprints 允许的对端证书指纹；空列表表示清除（回到「只看 CA 链」）
         * @throws CoreException 任一字符串不是 64 位小写十六进制；或服务端角色在
         *         `setClientCertificateRequired(true)` 之前设非空名单——名单挂在证书校验上，
         *         校验没开时它一次都不会执行，属于配置错误，故当场拒绝而不是留一份死判据
         * @note 服务端角色作用于客户端证书校验；客户端角色作用于对端（服务端）证书校验，
         *       在 `enableClientPeerVerification()` 那一刻随策略装上（本方法的即时生效分支按
         *       当前已启用的校验模式走）
         * @note 名单本身即时生效：校验回调读的是挂在 SSL_CTX 上的共享登记，本次替换之后的
         *       下一次校验（含已建连接上的后续握手）读到的就是新名单；校验模式不追溯——
         *       按 `SSL_VERIFY_NONE` 建好的 SSL 不会因为这次调用开始校验，要新连接都校验就先
         *       调 `setClientCertificateRequired(true)` / `enableClientPeerVerification()`
         * @see setClientCertificateRequired(), enableClientPeerVerification()
         */
        void setPeerFingerprintAllowlist(std::vector<std::string> sha256HexFingerprints) const;

        /**
         * @brief 为已建立的连接创建一个新的 SSL 对象。
         * @param fileDescriptor 已连接的 socket 文件描述符（用于 SSL_set_fd 设置底层描述符）
         * @return SSL 对象指针，所有权转移给调用者（通常由 TlsSocket 持有）；
         * @throws CoreException SSL_new 返回空，或 SSL_set_fd 绑定失败（文件描述符已关闭
         *         或不是套接字）。本方法不返回 nullptr：失败一律抛出，且绑定失败时
         *         已释放刚创建的 SSL 对象，不会泄漏
         */
        SSL *createSSL(int fileDescriptor) const;

        /**
         * @brief 获取底层的 SSL_CTX 原生句柄。
         * @return SSL_CTX* 指针
         * @warning 只是借出指针，不加引用：调用方不得 SSL_CTX_free 它，也不得跨一次
         *          reloadCertificate() 继续持有（换代时旧上下文按引用计数释放，本函数没有计数）。
         *          要在新上下文生效后继续建会话，就重新取一次；需要在握手里活过换代的对象请走
         *          createSSL()，它自带与换代互斥的引用
         */
        [[nodiscard]] SSL_CTX *nativeHandle() const;

        /**
         * @brief 用上次 loadCertificate() 记下的路径重新加载证书与私钥，成功则整台换用新上下文
         * @return true 新证书已生效（此后新建的连接用它）；false 表示没有可轮换的证书或新证书
         *         加载失败，此时旧证书原样继续服务
         * @note 有意不带参数：续期的标准流程是「新证书覆盖到原路径」（certbot 与 ACME 客户端都
         *       这么做），复用上次记下的路径可避免调用方传错路径而悄悄换掉身份
         * @note 先在新上下文上把加固与已加载的 CA、对端校验开关、OCSP 响应原样复现完，成功
         *       之后才整台换掉；任一步失败都不碰旧上下文（漏掉对端校验会让一次续期悄悄关掉 mTLS）
         * @note 与 createSSL() 互斥：OpenSSL 不允许在其它线程正用它创建 SSL 时改同一个 SSL_CTX，
         *       因此换代粒度是整台上下文，而不是就地改写
         * @note 已建立的连接不受影响：它们各自的 SSL 对象持有旧上下文的引用，最后一个引用消失前
         *       旧上下文不会被释放
         * @see loadCertificate()
         */
        bool reloadCertificate();

        /**
         * @brief 加载 OCSP 响应文件（DER 格式），此后握手按客户端请求装订（stapling）
         * @param ocspResponseFile OCSP 响应文件路径（DER；通常由 ACME 客户端随证书一并产出）
         * @return 文件不可读、内容为空或不是合法 DER 编码都返回 false，且不做任何变更；
         *         成功则此后新建的 SSL 会按需装订
         * @note 与证书同为「路径即身份」的续期形态：reloadCertificate() 按原路径重读，与证书一起换
         * @note 可在服务运行中调用：数据按上下文存储、读取侧无锁，已建立的连接不受影响
         * @note OpenSSL 3.x 只对非自签名的叶证书装订，并按响应中的序列号与签发者名哈希匹配当前
         *       证书；自签名部署下不会装订，这是 OpenSSL 的策略而非本类能绕过的
         */
        bool loadOcspResponse(const std::string &ocspResponseFile) const;

        /**
         * @brief 装载会话票据密钥，让多个上下文（多进程 worker、多台机器、换代前后）互相认得对方签的票据
         * @param keyFiles 密钥文件路径列表，二进制内容，每份 48 或 80 字节
         *        （`openssl rand 48 > ticket.key` 即可产出；48 走 AES-128、80 走 AES-256，可混用）。
         *        首份用于签发新票据，其余只用于解开轮换窗口内旧密钥签发的票据
         * @throws CoreException 列表为空、某份文件读不出来或为空、某份长度既不是 48 也不是 80；
         *         消息点名是哪一份文件。口径与本类的 loadCertificate() 系列不同（那些返回 false，
         *         原因留在 OpenSSL 错误栈里可查）：文件读不出来在 OpenSSL 那边没有记录，只回一个
         *         false 等于什么都不说，而这类配置错误的表现恰恰是「恢复命中率莫名归零」
         * @note 长度决定 HMAC 段与 AES 段怎么切，写错就是配置错误：当场拒绝好过静默退化成
         *       「一张票据都不发」
         * @note 不装载时按 OpenSSL 默认，每个 SSL_CTX 自己随机生成一份密钥，于是有两处代价：
         *       ①多进程/多机之间票据互不通用，客户端第二次连接若被 SO_REUSEPORT 分到另一个
         *       worker，恢复必然落空、只能退回全量握手；②reloadCertificate() 换代后旧票据全废。
         *       各进程装载同一份密钥文件即同时消除这两条（nginx 的 ssl_session_ticket_key 同此形态）
         * @note 与证书、OCSP 同为「路径即身份」：reloadCertificate() 按原路径重读密钥并在新上下文上复现，
         *       重读失败则整次换代失败、旧上下文继续服务（与 OCSP 重读同一语义）
         * @note 轮换：把新密钥插到列表首位、旧的留在后面，旧票据仍解得开且 OpenSSL 会顺手换发一张
         *       新密钥签的票据；等旧票据全部过期后再把尾部那份摘掉。可在服务运行中调用，
         *       替换是原子的整份快照，握手线程要么看到旧的整份、要么看到新的整份
         * @note 密钥文件按私钥同级保管（属主可读、不入版本库）：拿到它就能解开本服务签发的所有票据，
         *       进而解密被抓走的会话
         * @see SessionTicketKeyRing, reloadCertificate()
         */
        void loadSessionTicketKeys(const std::vector<std::string> &keyFiles) const;

        /**
         * @brief 客户端一侧的默认校验：必须验对端证书，信任库按策略给的 CA，没给就用系统信任库
         * @details 与 `setClientCertificateRequired()` 的区别是方向：那一套说的是「服务端要不要验客户端」，
         *          名字与判据都朝服务端。出站侧要的是另一件事——不验对端就等于任何受信 CA 签的证书都能
         *          冒充目标主机，所以这一句必须默认开启，且不能因为「调用方没配 CA」而静默降级成不校验。
         *          系统信任库那条与 `SSL_CTX_set_default_verify_paths` 一致（Linux 走 /etc/ssl/certs，
         *          Windows 走系统存储），只在策略没接管信任库时才补。
         * @note 主机名/SNI 的逐连接设置仍由调用方做（那是每个目标不同的事，不是上下文的事）
         */
        void enableClientPeerVerification() const;

        /**
         * @brief 出站校验是否真的开着
         * @details 判据取 SSL_CTX 上当前生效的校验模式，而不是「调用过 enableClientPeerVerification()」这一事实：
         *          设置可能被后续调用覆盖，也可能在换代中丢失，只有上下文此刻的取值能回答「这条 wss 会不会验服务端」。
         * @return true 角色是 Client 且校验模式带 SSL_VERIFY_PEER；false 其余全部情形（含服务端角色）
         * @note 只读查询，持上下文锁取一次快照；不改变任何配置
         */
        [[nodiscard]] bool isClientPeerVerificationEnabled() const;

    private:
        /**
         * @brief 新建一个 SSL_CTX 并施加全部安全加固与策略（构造与热轮换共用同一份，避免两处配置各自漂移）
         * @param role 本上下文站在哪一侧：服务端才挂 ALPN 选择与 OCSP 装订回调
         * @param policy 待施加的 TLS 策略
         * @return SSL_CTX* 已加固的上下文，所有权归调用方
         * @throws CoreException 创建失败或策略里某一项无法生效（调用方负责先释放已建的句柄）
         */
        [[nodiscard]] static SSL_CTX *createHardenedContext(Role role, const TlsPolicy &policy);

        /**
         * @brief 按当前策略施加「校验对端证书」模式：名单为空装默认校验，非空装指纹点名回调
         * @details 三处启用校验的地方（要求客户端证书、出站校验、换代复现）共用这一份，
         *          少走一处就是「某条路径上名单不生效」的藏身处。回调经 SSL_CTX 的 ex_data
         *          取回共享登记，生命周期跟随上下文，不解引用宿主对象
         * @param context 目标上下文（SSL_CTX 或换代时的新上下文）
         * @param mode SSL_VERIFY_* 位组合
         */
        void applyPeerVerification(SSL_CTX *context, int mode) const;

        /**
         * @brief 指纹点名回调：链验通之后，叶子证书的 SHA-256 必须落在名单里
         * @details 取不到宿主对象时拒绝（fail-closed）：宁可不放行也不静默退回只看链
         * @param preverifyOK OpenSSL 默认链校验的结论
         * @param storeContext 校验上下文
         * @return 1 放行；0 终止握手
         */
        [[nodiscard]] static int verifyPeerAllowlistCallback(int preverifyOK, X509_STORE_CTX *storeContext) noexcept;

        /**
         * @brief 把证书与私钥装进指定上下文并校验两者配对
         * @param context 目标上下文
         * @param certificateFile 证书文件路径（PEM）
         * @param keyFile 私钥文件路径（PEM）
         * @return true 装好且配对；false 任一环节失败（原因留在 OpenSSL 错误栈里）
         */
        [[nodiscard]] static bool installCertificate(SSL_CTX *context, const std::string &certificateFile, const std::string &keyFile);

        /**
         * @brief SNI 站点登记表：归一化主机名 → 该主名的上下文
         *
         * @details 存放在 SSL_CTX 的 ex_data 里而不是本类成员：选证书的回调在握手线程上运行，
         *          解引用一个可能已析构的 TlsContext 会悬垂（与 OCSP 装订数据同一条理由）。
         *          上下文按 shared_ptr 持有，登记过的站点在还有连接引用它之前不会被释放。
         */
        struct VirtualHostRegistry
        {
            /// 读多写少：每条握手的 server_name 都要读一次，只有登记与换代才写
            mutable std::shared_mutex                                 mutex;
            std::unordered_map<std::string, std::shared_ptr<SSL_CTX>> contexts; ///< 主机名 → 该主名的上下文
        };

        /**
         * @brief 对端指纹名单的共享登记：校验回调与 setter 之间的唯一交汇点
         *
         * @details 与 VirtualHostRegistry 同形同理由：回调在握手线程上读名单，而 setter 在配置
         *          线程上整体替换——状态不能放在宿主 TlsContext 里（回调运行时宿主可能已析构，
         *          裸读成员又是一场无同步数据竞争）。读写各持共享/独占锁；名单是「链验之上再点名」，
         *          读错一次就放错人。
         */
        struct PeerFingerprintRegistry
        {
            /// 每条握手的叶子证书校验都要读一次，只有设置与换代才写
            mutable std::shared_mutex mutex;
            std::vector<std::string>  fingerprints; ///< 允许的叶子证书 SHA-256（64 位小写十六进制）
        };

        /**
         * @brief 一份站点证书的路径对：reloadCertificate() 按它重读并重建上下文
         *
         * @details 存路径而不存已加载的上下文，与默认证书一样是「路径即身份」：运维替换文件后重载即可生效，
         *          本类不必知道文件何时变了。代价是重载那一刻文件必须已经落好并自洽（证书与私钥配对），
         *          否则这一个站点会被跳过而其余站点照常换代——部分成功是刻意的，不至于一台坏证书拖垮整台。
         */
        struct HostCertificateFiles
        {
            std::string hostName;        ///< 归一化后的主机名，即比对键
            std::string certificateFile; ///< 证书链路径（PEM）
            std::string keyFile;         ///< 私钥路径（PEM）
        };

        /**
         * @brief 把 SSL_CTX 收进 shared_ptr：登记的站点按引用计数释放，握手中不会被抽走
         * @param context 已创建好的上下文，所有权交给返回的 shared_ptr
         * @return 持有该上下文的 shared_ptr
         */
        [[nodiscard]] static std::shared_ptr<SSL_CTX> adoptContext(SSL_CTX *context);

        /**
         * @brief 取 SNI 登记表的 ex_data 下标（首次调用时注册，释放回调 delete 持有者）
         * @return int 下标；注册失败返回 -1，调用方据此跳过 SNI 能力
         */
        [[nodiscard]] static int virtualHostRegistryIndex();

        /**
         * @brief 取指定上下文上的 SNI 登记表
         * @param context 目标上下文
         * @return 登记表指针；这份上下文还没登记过站点（或 ex_data 注册失败）时为空指针
         */
        [[nodiscard]] static VirtualHostRegistry *registryOf(SSL_CTX *context);

        /**
         * @brief 在指定上下文上备好 SNI 登记表并挂上选站回调（已有则原样交回）
         * @param context 主上下文
         * @return 登记表指针；ex_data 注册失败时为空指针（此时 SNI 能力整体不可用）
         */
        [[nodiscard]] static VirtualHostRegistry *ensureRegistry(SSL_CTX *context);

        /**
         * @brief 取对端指纹登记的 ex_data 下标（首次调用时注册，释放回调 delete 持有者）
         * @return int 下标；注册失败返回 -1，调用方据此让名单判据整体 fail-closed
         */
        [[nodiscard]] static int peerFingerprintRegistryIndex();

        /**
         * @brief 取指定上下文上的对端指纹登记
         * @param context 目标上下文
         * @return 登记指针；还没挂过（或 ex_data 注册失败）时为空指针
         */
        [[nodiscard]] static PeerFingerprintRegistry *peerFingerprintRegistryOf(SSL_CTX *context);

        /**
         * @brief 在指定上下文上备好对端指纹登记（已有则原样交回）
         * @param context 目标上下文
         * @return 登记指针；ex_data 注册失败时为空指针（此时名单判据整体 fail-closed）
         */
        [[nodiscard]] static PeerFingerprintRegistry *ensurePeerFingerprintRegistry(SSL_CTX *context);

        /**
         * @brief OpenSSL 的 servername 回调：按 ClientHello 里的 server_name 换成该站点的上下文
         * @param ssl 当前握手对象
         * @param alert 出参：要送出的告警码（本实现不填，交给 OpenSSL 的默认告警）
         * @param arg 回调参数（未使用：登记表从上下文自己的 ex_data 取）
         * @return int SSL_TLSEXT_ERR_OK 继续握手（含「没带 SNI」「名字没登记过」「本端分配失败」三条，都用默认证书）；
         *         SSL_TLSEXT_ERR_ALERT_FATAL 只在换上下文本身失败时给
         * @note 标记 noexcept 是这里的外部契约而不是优化提示：本函数经 C 函数指针挂进 OpenSSL，
         *       栈展开要穿过 C 帧（未定义行为），所以实现内必须自带兜底 catch，且告警通路自身
         *       失败也不许穿出去。
         */
        static int selectContextByServerName(SSL *ssl, int *alert, void *arg) noexcept;

        /**
         * @brief 新建一份加固过的站点上下文并装上证书
         * @param policy 与本服务一致的策略（漏掉它，登记的站点就会用默认档跑，弱套件照样能谈成）
         * @param role 本上下文的角色
         * @param certificateFile 证书链路径
         * @param keyFile 私钥路径
         * @return std::shared_ptr<SSL_CTX> 装好的上下文；证书读不出来、不是合法 PEM 或两者不配对时为空
         */
        [[nodiscard]] static std::shared_ptr<SSL_CTX> buildHostContext(const TlsPolicy &policy, Role role, const std::string &certificateFile, const std::string &keyFile);

        /**
         * @brief 把主机名收成比对键：折成小写 ASCII、去掉结尾的根点
         * @param hostName 登记时给出的名字
         * @return std::string 归一化后的键；空名字交回空串，由调用方拒绝
         */
        [[nodiscard]] static std::string serverNameKey(std::string_view hostName);

        SSL_CTX *m_context{nullptr}; ///< OpenSSL SSL_CTX 句柄，RAII 管理
        /// 构造时给定的 TLS 策略：热轮换要在新上下文上原样复现，否则一次续期就把策略悄悄换回默认档。
        /// 与下面几项同理由为 mutable——加载类接口改的是 SSL_CTX 的内容而不是本对象的身份，
        /// 而 CA 文件这类配置既可能从构造函数进来、也可能事后 loadClientCertificateAuthority() 补
        mutable TlsPolicy  m_policy;
        Role               m_role{Role::Server}; ///< 本上下文的角色，同样要在换代时复现（构造之后不再变）
        mutable std::mutex m_contextMutex;       ///< 保护 m_context 的读取与整台换代（createSSL/reload 互斥）

        // 下面五项记录「当前生效的配置」，供 reloadCertificate() 在新上下文上原样复现。
        // 加载类接口都是 const（它们改的是 SSL_CTX 内容而不是本对象的身份），因此这几项为 mutable
        mutable std::string              m_certificateFile;       ///< 上次成功加载的证书路径；空表示还没加载过，reloadCertificate() 据此判断
        mutable std::string              m_keyFile;               ///< 上次成功加载的私钥路径
        mutable std::string              m_ocspResponseFile;      ///< 已加载的 OCSP 响应路径；换代时按此重读，空表示没加载过
        mutable std::vector<std::string> m_sessionTicketKeyFiles; ///< 已装载的票据密钥文件路径，首份用于签发、其余只用于解开旧票据；换代时按此重读，空表示没装载过

        /// 已按主机名登记的站点证书（键已归一化），reloadCertificate() 据此重建每一张上下文；
        /// 空表示从未登记过，主上下文因此不挂 SNI 回调
        mutable std::vector<HostCertificateFiles> m_hostCertificateFiles;

        mutable bool m_clientCertificateRequired{false};        ///< 是否要求并校验对端证书（换代时同样要复现）
        mutable bool m_clientCertificateAuthorityLoaded{false}; ///< 是否已成功加载校验对端证书的 CA
    };
} // namespace AsynGyanis::Core
