/* Host-side unit test for md5.c + rtsp_auth.c (no camera needed):
 *   make test-auth
 * Expected Digest values were computed independently with Python's
 * hashlib (see the commit that added this file). */
#include <stdio.h>
#include <string.h>

#include "md5.h"
#include "rtsp_auth.h"

static int g_fail, g_total;

#define CHECK(cond, name) do {                                   \
        g_total++;                                               \
        if (cond) printf("ok   %s\n", name);                     \
        else { printf("FAIL %s\n", name); g_fail++; }           \
    } while (0)

static void md5_case(const char *in, const char *want) {
    char got[33];
    md5_hex(in, strlen(in), got);
    char name[128];
    snprintf(name, sizeof(name), "md5(\"%.40s\")", in);
    CHECK(strcmp(got, want) == 0, name);
}

static void write_conf(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    fputs(text, f);
    fclose(f);
}

#define NONCE "0123456789abcdef0123456789abcdef"
#define URI   "rtsp://192.168.50.4:554/"

static rtsp_auth_result chk(const char *hdr, const char *method) {
    return rtsp_auth_check(hdr, hdr ? strlen(hdr) : 0, method, strlen(method), NONCE);
}

int main(int argc, char **argv) {
    const char *conf = argc > 1 ? argv[1] : "test_rtsp_auth.conf";

    /* RFC 1321 appendix A.5 test suite */
    md5_case("", "d41d8cd98f00b204e9800998ecf8427e");
    md5_case("a", "0cc175b9c0f1b6a831c399e269772661");
    md5_case("abc", "900150983cd24fb0d6963f7d28e17f72");
    md5_case("message digest", "f96b697d7cb7938d525a2f31aaf161d0");
    md5_case("abcdefghijklmnopqrstuvwxyz", "c3fcd3d76192e4007dfb496cca67e13b");
    md5_case("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789",
             "d174ab98d277d9f5a5611c2c9f419d9f");
    md5_case("1234567890123456789012345678901234567890"
             "1234567890123456789012345678901234567890",
             "57edf4a22be3c955ac49da2e2107b67a");
    {   /* split updates across block boundaries */
        md5_ctx c; uint8_t d[16]; char hex[33];
        const char *s = "1234567890123456789012345678901234567890"
                        "1234567890123456789012345678901234567890";
        md5_init(&c);
        for (size_t i = 0; i < strlen(s); i += 7)
            md5_update(&c, s + i, strlen(s) - i < 7 ? strlen(s) - i : 7);
        md5_final(&c, d);
        md5_to_hex(d, hex);
        CHECK(strcmp(hex, "57edf4a22be3c955ac49da2e2107b67a") == 0, "md5 chunked");
    }

    /* No config file / no rtsp_user: auth off, everything passes */
    rtsp_auth_load("does/not/exist.conf");
    CHECK(!rtsp_auth_enabled() && chk(NULL, "DESCRIBE") == RTSP_AUTH_OK, "no file: off");
    write_conf(conf, "hostname=IPC-test\ntelnet=1\n");
    rtsp_auth_load(conf);
    CHECK(!rtsp_auth_enabled(), "no rtsp_user: off");
    write_conf(conf, "rtsp_user=\nrtsp_ha1=72ae01968ae68fcefedafd4bc4902b7d\n");
    rtsp_auth_load(conf);
    CHECK(!rtsp_auth_enabled(), "empty rtsp_user: off");

    /* User without a valid HA1: on, but nothing matches (fails closed) */
    write_conf(conf, "rtsp_user=admin\nrtsp_ha1=xyz\n");
    rtsp_auth_load(conf);
    CHECK(rtsp_auth_enabled(), "bad ha1: on");
    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI "\", response=\"d9869dc8b27d1617c0bc32d097c7ec6e\"",
              "DESCRIBE") == RTSP_AUTH_BAD, "bad ha1: right password refused");

    /* admin / s3cret, HA1 upper-case and CRLF line ends, last key wins */
    write_conf(conf, "rtsp_user=old\r\nrtsp_user=admin\r\n"
                     "rtsp_ha1=72AE01968AE68FCEFEDAFD4BC4902B7D\r\n");
    rtsp_auth_load(conf);
    CHECK(rtsp_auth_enabled(), "valid: on");

    CHECK(chk(NULL, "DESCRIBE") == RTSP_AUTH_MISSING, "no header -> challenge");
    CHECK(chk("Basic YWRtaW46czNjcmV0", "DESCRIBE") == RTSP_AUTH_MISSING,
          "Basic -> Digest challenge, not accepted");

    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI "\", response=\"d9869dc8b27d1617c0bc32d097c7ec6e\"",
              "DESCRIBE") == RTSP_AUTH_OK, "RFC 2069 style (no qop) ok");
    CHECK(chk("Digest username=\"admin\",realm=\"IPCamera\",nonce=\"" NONCE "\","
              "uri=\"" URI "\",response=\"D9869DC8B27D1617C0BC32D097C7EC6E\",algorithm=MD5",
              "DESCRIBE") == RTSP_AUTH_OK, "no spaces, upper-case response, algorithm=MD5");
    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI "streamid=0\", qop=auth, nc=00000001, cnonce=\"0a4f113b\", "
              "response=\"8a03a38cd3cec91bd88fc7ca8c31c314\"",
              "SETUP") == RTSP_AUTH_OK, "qop=auth ok");

    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI "\", response=\"d9869dc8b27d1617c0bc32d097c7ec6e\"",
              "PLAY") == RTSP_AUTH_BAD, "response bound to the method");
    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI "\", response=\"50101afefba241af0ea955626a4b756a\"",
              "DESCRIBE") == RTSP_AUTH_BAD, "wrong password");
    CHECK(chk("Digest username=\"root\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI "\", response=\"d9869dc8b27d1617c0bc32d097c7ec6e\"",
              "DESCRIBE") == RTSP_AUTH_BAD, "wrong user");
    CHECK(chk("Digest username=\"admin\", realm=\"Other\", nonce=\"" NONCE "\", "
              "uri=\"" URI "\", response=\"d9869dc8b27d1617c0bc32d097c7ec6e\"",
              "DESCRIBE") == RTSP_AUTH_BAD, "wrong realm");
    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI "\", response=\"d9869dc8b27d1617c0bc32d097c7ec6e\", "
              "algorithm=SHA-256", "DESCRIBE") == RTSP_AUTH_BAD, "SHA-256 refused");
    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", "
              "nonce=\"ffffffffffffffffffffffffffffffff\", "
              "uri=\"" URI "\", response=\"5a82316c8504880e1c33b4540a30eadc\"",
              "DESCRIBE") == RTSP_AUTH_STALE, "old nonce, right password -> stale");
    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI, "DESCRIBE") == RTSP_AUTH_BAD, "unterminated quote");
    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\"",
              "DESCRIBE") == RTSP_AUTH_BAD, "no response field");
    CHECK(chk("Digest username=\"admin\", realm=\"IPCamera\", nonce=\"" NONCE "\", "
              "uri=\"" URI "\", qop=auth, response=\"8a03a38cd3cec91bd88fc7ca8c31c314\"",
              "SETUP") == RTSP_AUTH_BAD, "qop without nc/cnonce");
    {
        char big[1100] = "Digest username=\"";
        memset(big + strlen(big), 'a', 1000);
        strcat(big, "\"");
        CHECK(chk(big, "DESCRIBE") == RTSP_AUTH_BAD, "oversized field");
    }

    {
        char a[33], b[33];
        rtsp_auth_new_nonce(a);
        rtsp_auth_new_nonce(b);
        CHECK(strlen(a) == 32 && strcmp(a, b) != 0, "nonces 32 hex and distinct");
    }

    remove(conf);
    printf("%d/%d passed\n", g_total - g_fail, g_total);
    return g_fail != 0;
}
