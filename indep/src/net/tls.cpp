// TLS client (Tls.hpp) on mbedTLS 3.6, adapted from the NFS3 port's src/online/tls.c.
#include "indep/src/net/Tls.hpp"
#include "indep/src/net/Tcp.hpp"
#include "indep/inc/NetPlay.hpp"
#include "indep/src/net/ca_roots.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/platform_time.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <bcrypt.h>
#  ifdef _MSC_VER
#    pragma comment(lib,"bcrypt.lib")
#  endif
#elif defined(__PPU__)
#  include <lv2/system.h>
#elif defined(__vita__)
#  include <psp2/kernel/rng.h>
#else
#  include <sys/random.h>
#endif

// The platform's random source, which mbedTLS's entropy pool draws on (MBEDTLS_ENTROPY_HARDWARE_ALT).
extern "C" int mbedtls_hardware_poll(void*,unsigned char* out,size_t length,size_t* produced)
{
#if defined(_WIN32)
    if (BCryptGenRandom(nullptr,out,static_cast<ULONG>(length),BCRYPT_USE_SYSTEM_PREFERRED_RNG)!=0) return -1;
#elif defined(__PPU__)
    for (size_t at=0;at<length;) { // at most 0x1000 bytes per call
        const size_t part=length-at>0x1000?0x1000:length-at;
        if (sysGetRandomNumber(out+at,part)!=0) return -1;
        at+=part;
    }
#elif defined(__vita__)
    for (size_t at=0;at<length;) { // at most 64 bytes per call
        const size_t part=length-at>64?64:length-at;
        if (sceKernelGetRandomNumber(out+at,part)<0) return -1;
        at+=part;
    }
#else
    for (size_t at=0;at<length;) {
        const ssize_t part=getrandom(out+at,length-at,0);
        if (part<=0) return -1;
        at+=static_cast<size_t>(part);
    }
#endif
    *produced=length;
    return 0;
}

extern "C" mbedtls_ms_time_t mbedtls_ms_time(void)
{
    return static_cast<mbedtls_ms_time_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

namespace hp2::net {
namespace {
struct Shared {
    int ready=0; // 0 not tried, 1 ready, -1 failed
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_x509_crt roots;
} shared;

bool Prepare()
{
    if (shared.ready) return shared.ready>0;
    shared.ready=-1;
    mbedtls_entropy_init(&shared.entropy);mbedtls_ctr_drbg_init(&shared.drbg);mbedtls_x509_crt_init(&shared.roots);
    char detail[64];
    int result=mbedtls_ctr_drbg_seed(&shared.drbg,mbedtls_entropy_func,&shared.entropy,
        reinterpret_cast<const unsigned char*>("nfshp2-online"),13);
    if (result) {std::snprintf(detail,sizeof(detail),"random generator failed (-%x)",static_cast<unsigned>(-result));Report("online.tls",detail);return false;}
    result=mbedtls_x509_crt_parse(&shared.roots,reinterpret_cast<const unsigned char*>(ca_roots_pem),sizeof(ca_roots_pem));
    if (result<0) {std::snprintf(detail,sizeof(detail),"root certificates rejected (-%x)",static_cast<unsigned>(-result));Report("online.tls",detail);return false;}
    shared.ready=1;
    return true;
}

int BioSend(void* context,const unsigned char* data,size_t size);
int BioReceive(void* context,unsigned char* data,size_t size);
} // namespace

struct Tls {
    int handle=-1;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config config;
};

namespace {
int BioSend(void* context,const unsigned char* data,size_t size)
{
    const int result=TcpSend(static_cast<Tls*>(context)->handle,data,static_cast<int>(size));
    return result==kTcpAgain?MBEDTLS_ERR_SSL_WANT_WRITE:result<0?MBEDTLS_ERR_SSL_INTERNAL_ERROR:result;
}
int BioReceive(void* context,unsigned char* data,size_t size)
{
    const int result=TcpReceive(static_cast<Tls*>(context)->handle,data,static_cast<int>(size));
    return result==kTcpAgain?MBEDTLS_ERR_SSL_WANT_READ:result<0?MBEDTLS_ERR_SSL_INTERNAL_ERROR:result; // 0: closed
}
} // namespace

void TlsRandom(void* data,int size)
{
    if (Prepare()) mbedtls_ctr_drbg_random(&shared.drbg,static_cast<unsigned char*>(data),static_cast<size_t>(size));
}

Tls* TlsOpen(int handle,const char* host)
{
    if (!Prepare()) return nullptr;
    auto* tls=new Tls;tls->handle=handle;
    mbedtls_ssl_init(&tls->ssl);mbedtls_ssl_config_init(&tls->config);
    bool failed=mbedtls_ssl_config_defaults(&tls->config,MBEDTLS_SSL_IS_CLIENT,MBEDTLS_SSL_TRANSPORT_STREAM,MBEDTLS_SSL_PRESET_DEFAULT)!=0;
    if (!failed) {
        mbedtls_ssl_conf_authmode(&tls->config,MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&tls->config,&shared.roots,nullptr);
        mbedtls_ssl_conf_rng(&tls->config,mbedtls_ctr_drbg_random,&shared.drbg);
        failed=mbedtls_ssl_setup(&tls->ssl,&tls->config)!=0 || mbedtls_ssl_set_hostname(&tls->ssl,host)!=0;
    }
    if (failed) {
        Report("online.tls","setup failed");
        mbedtls_ssl_free(&tls->ssl);mbedtls_ssl_config_free(&tls->config);delete tls;
        return nullptr;
    }
    mbedtls_ssl_set_bio(&tls->ssl,tls,BioSend,BioReceive,nullptr);
    return tls;
}

int TlsHandshake(Tls* tls)
{
    const int result=mbedtls_ssl_handshake(&tls->ssl);
    if (result==0) return 1;
    if (result==MBEDTLS_ERR_SSL_WANT_READ || result==MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
    const std::uint32_t verify=mbedtls_ssl_get_verify_result(&tls->ssl);
    char detail[80];
    std::snprintf(detail,sizeof(detail),"handshake failed (-%x)%s",static_cast<unsigned>(-result),
        verify && verify!=0xffffffffu?" certificate not trusted":"");
    Report("online.tls",detail);
    return -1;
}

int TlsSend(Tls* tls,const void* data,int size)
{
    const int result=mbedtls_ssl_write(&tls->ssl,static_cast<const unsigned char*>(data),static_cast<size_t>(size));
    if (result>=0) return result;
    return result==MBEDTLS_ERR_SSL_WANT_READ || result==MBEDTLS_ERR_SSL_WANT_WRITE?0:-1;
}

int TlsReceive(Tls* tls,void* data,int size)
{
    const int result=mbedtls_ssl_read(&tls->ssl,static_cast<unsigned char*>(data),static_cast<size_t>(size));
    if (result>0) return result;
    if (result==MBEDTLS_ERR_SSL_WANT_READ || result==MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
    return -1; // 0 (closed), close-notify or an error
}

void TlsClose(Tls* tls)
{
    if (!tls) return;
    mbedtls_ssl_close_notify(&tls->ssl);
    mbedtls_ssl_free(&tls->ssl);mbedtls_ssl_config_free(&tls->config);
    TcpClose(tls->handle);
    delete tls;
}

} // namespace hp2::net
