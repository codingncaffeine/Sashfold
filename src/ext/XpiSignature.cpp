#include "ext/XpiSignature.h"

#include "core/Base64.h"
#include "crypto/Sha2.h"
#include "net/tls/Der.h"
#include "net/tls/X509.h"

#include <mutex>
#include <optional>
#include <set>
#include <string_view>

namespace {

// Mozilla's root for the signing of add-ons, under which every package its
// store hands out is signed.
constexpr std::string_view signing_root_pem = R"PEM(
-----BEGIN CERTIFICATE-----
MIIGZTCCBE2gAwIBAgIBATANBgkqhkiG9w0BAQwFADB9MQswCQYDVQQGEwJVUzEc
MBoGA1UEChMTTW96aWxsYSBDb3Jwb3JhdGlvbjEvMC0GA1UECxMmTW96aWxsYSBB
TU8gUHJvZHVjdGlvbiBTaWduaW5nIFNlcnZpY2UxHzAdBgNVBAMTFnJvb3QtY2Et
cHJvZHVjdGlvbi1hbW8wIhgPMjAyNDAyMDEwMDAwMDBaGA8yMjAwMTIwMzAwMDAw
MFowfTELMAkGA1UEBhMCVVMxHDAaBgNVBAoTE01vemlsbGEgQ29ycG9yYXRpb24x
LzAtBgNVBAsTJk1vemlsbGEgQU1PIFByb2R1Y3Rpb24gU2lnbmluZyBTZXJ2aWNl
MR8wHQYDVQQDExZyb290LWNhLXByb2R1Y3Rpb24tYW1vMIICIDANBgkqhkiG9w0B
AQEFAAOCAg0AMIICCAKCAgEAtLth11268Mt+vjD3in+Y4KAEjHzDc+5iVgXnCYL5
U3+IRyWy8zD7CFGrsyPRhKS3x3WesM0shTm+ADPg9ZsQFobmSdzAwCTn9wdUbOkK
Kx65fKqpTbTxqnqZ6TSXC6OybEqqhNzVJu9jIKiB0YE0bKlLPuyyDxnu9utlPjf0
9Cz2FS3uK2dkQx6GmYWGO2vfuPZhziP4NmBQfvcmYxPl3aZU9pAYAOD/HW+4uyNL
SIuG9AdDesvTIS/gkWScsXRXtsAcpCV9eC7IXirDNWsx42Tuekija1vFQCUy5KUc
QprIk69PH5z8gypmnmdAbbLoInHYqXGaV64iBprGWyNdqucrsI0hC3ZA1elGo6Np
/tsLObl6z9+Nl+9VoloQv3ReXc9SyrYwXZlJMWkDDj/7obVxCga2aNaLpw0UMdY+
/kpEOARMIwd0hLa+1w1hjnDiJKCWVjwAnwSwtzyQgVo0wMgZbndAuZ9wsva3oAAJ
ziKiNbdehlNpWkYe3pSe4D0TYEIMC13mXBccOsL8ohHJgozhEOjzPFEI7YTrCpbM
zIZSsL48jhg6M7ZKkgcv7/gLMezltkO65VXymqy9JkRGXUjH6Mt804LTFQjNL4TZ
es3L3+RzTaKaBHYOcrl6NnIWdadSfqvOm9BuciUTHk9vojlWNhEN+7R66lFEZ3As
uLsCAQOjge0wgeowDAYDVR0TBAUwAwEB/zAOBgNVHQ8BAf8EBAMCAQYwFgYDVR0l
AQH/BAwwCgYIKwYBBQUHAwMwHQYDVR0OBBYEFLO86lh0q+FueCqyq5wjHqhjLJe3
MIGSBgNVHSMEgYowgYehgYGkfzB9MQswCQYDVQQGEwJVUzEcMBoGA1UEChMTTW96
aWxsYSBDb3Jwb3JhdGlvbjEvMC0GA1UECxMmTW96aWxsYSBBTU8gUHJvZHVjdGlv
biBTaWduaW5nIFNlcnZpY2UxHzAdBgNVBAMTFnJvb3QtY2EtcHJvZHVjdGlvbi1h
bW+CAQEwDQYJKoZIhvcNAQEMBQADggIBAAAJuN23qDiyAZ8y9DhqTfIfdYBXC7jg
f7p5DNCj6mcfLxCMLuSvLljYWm0IfHYs5W0lnQgm8+N0m3SAjQd18AzWfXNklFjZ
1EcP8MRU/keFEk9SmeHZhP916jQfqQvB45w4QwPcJG0nPkWsYzceqD3uL5g2g4Jg
gk+WYWmtE4eeM2BX6cT0itMErYKWei3SF09TdrCX+XpHMixg4nnDdsGe9wxc8F/o
diQ48f/7AZo06moMyZvIH4PPcVt0osAU18fLO0RrVJkupMraxbM1XXL1UwJlyV+p
kvJutX2xBB1f1BA3xPl3NlQneaLIm3JFsw0r7t0z0n1shC6xCi4+t3Fh6Z38CnbS
WwAe5rA2OCQYMjsehxRK9BhmDCG8U65GVd9t8nV4iEJFTrjntBDEFtVD5s4Qnlyv
OUrWd2du4dLCs+WW2E6+R7jZtrsIqFD6qwCLqcgBgC9CM9UgHeUBOixmZLBKCNDE
N1sRkmcVwXcCl5btdgVVq74Mgsd38xsmYuFoMi6nbDLllm6T2ql8LZExyX2i/vo0
pxhEVRaFwj1J1r3TRNXksjdqFcgpNCMf2FRbjDGtVLXRVG0DCCGRayigKgdH78qM
HpdXrbaTDFsfMLTAMnGFnqOZMuMobNJS5M6/vqdepoC8L7xmI5dQgW8YGyymr8DP
gchMof0tylgn
-----END CERTIFICATE-----
)PEM";

// The two certificates between that root and a package's own, for a
// package that does not bring them.
constexpr std::string_view signing_intermediates_pem = R"PEM(
-----BEGIN CERTIFICATE-----
MIIHMzCCBRugAwIBAgIFFxRnUIAwDQYJKoZIhvcNAQEMBQAwfTELMAkGA1UEBhMC
VVMxHDAaBgNVBAoTE01vemlsbGEgQ29ycG9yYXRpb24xLzAtBgNVBAsTJk1vemls
bGEgQU1PIFByb2R1Y3Rpb24gU2lnbmluZyBTZXJ2aWNlMR8wHQYDVQQDExZyb290
LWNhLXByb2R1Y3Rpb24tYW1vMCIYDzIwMTUwMzE3MDAwMDAwWhgPMjEwMDEyMDMw
MDAwMDBaMIGnMQswCQYDVQQGEwJVUzEcMBoGA1UEChMTTW96aWxsYSBDb3Jwb3Jh
dGlvbjEvMC0GA1UECxMmTW96aWxsYSBBTU8gUHJvZHVjdGlvbiBTaWduaW5nIFNl
cnZpY2UxJjAkBgNVBAMTHXNpZ25pbmdjYTEuYWRkb25zLm1vemlsbGEub3JnMSEw
HwYJKoZIhvcNAQkBFhJmb3hzZWNAbW96aWxsYS5jb20wggIiMA0GCSqGSIb3DQEB
AQUAA4ICDwAwggIKAoICAQC/qluiiI+wO6qGA4vH7cHvWvXpdju9JnvbwnrbYmxh
tUpfS68LbdjGGtv7RP6F1XhHT4MU3v4GuMulH0E4Wfalm8evsb3tBJRMJPICJX5U
CLi6VJ6J2vipXSWBf8xbcOB+PY5Kk6L+EZiWaepiM23CdaZjNOJCAB6wFHlGe+zU
k87whpLa7GrtrHjTb8u9TSS+mwjhvgfP8ILZrWhzb5H/ybgmD7jYaJGIDY/WDmq1
gVe03fShxD09Ml1P7H38o5kbFLnbbqpqC6n8SfUI31MiJAXAN2e6rAOM8EmocAY0
EC5KUooXKRsYvHzhwwHkwIbbe6QpTUlIqvw1MPlQPs7Zu/MBnVmyGTSqJxtYoklr
0MaEXnJNY3g3FDf1R0Opp2/BEY9Vh3Fc9Pq6qWIhGoMyWdueoSYa+GURqDbsuYnk
7ZkysxK+yRoFJu4x3TUBmMKM14jQKLgxvuIzWVn6qg6cw7ye/DYNufc+DSPSTSak
SsWJ9IPxiAU7xJ+GCMzaZ10Y3VGOybGLuPxDlSd6KALAoMcl9ghB2mvfB0N3wv6u
WnbKuxihq/qDps+FjliNvr7C66mIVH+9rkyHIy6GgIUlwr7E88Qqw+SQeNeph6NI
Y85PL4p0Y8KivKP4J928tpp18wLuHNbIG+YaUk5WUDZ6/2621pi19UZQ8iiHxN/X
KQIDAQABo4IBiTCCAYUwDAYDVR0TBAUwAwEB/zAOBgNVHQ8BAf8EBAMCAQYwFgYD
VR0lAQH/BAwwCgYIKwYBBQUHAwMwHQYDVR0OBBYEFBY++xz/DCuT+JsV1y2jwuZ4
YdztMIGoBgNVHSMEgaAwgZ2AFLO86lh0q+FueCqyq5wjHqhjLJe3oYGBpH8wfTEL
MAkGA1UEBhMCVVMxHDAaBgNVBAoTE01vemlsbGEgQ29ycG9yYXRpb24xLzAtBgNV
BAsTJk1vemlsbGEgQU1PIFByb2R1Y3Rpb24gU2lnbmluZyBTZXJ2aWNlMR8wHQYD
VQQDExZyb290LWNhLXByb2R1Y3Rpb24tYW1vggEBMDMGCWCGSAGG+EIBBAQmFiRo
dHRwOi8vYWRkb25zLm1vemlsbGEub3JnL2NhL2NybC5wZW0wTgYDVR0eBEcwRaFD
MCCCHi5jb250ZW50LXNpZ25hdHVyZS5tb3ppbGxhLm9yZzAfgh1jb250ZW50LXNp
Z25hdHVyZS5tb3ppbGxhLm9yZzANBgkqhkiG9w0BAQwFAAOCAgEAKTTFmoGTNjPd
T7NruchQNxokV/lT19bfdXvGVGBmYeWdCCOWshLzvxAJ9XVqbi1Nrl4CexJGts6p
RTPoJFgwZfbv6YKo1rCgbTB0bRBjucEOEwwv2hkRetdZRAdKon2wxvwbB3h8V54Z
4D+zCETq/+8rmEveGdMaO4b2LNgzToxlki6KXF/DGUYjzsB7yjEcAYvQGsZMkaeS
wNc2aT/Adj2mqbWpS5R/eA+yhv8KW1etAUzyaTUXyL3KrXyDXJJ5duMdfomQqqL6
EeGTxR9iTVqZUNfqw+3/WgJ3Wz2atRFRpkhM67KBJhj6fsWr84omUojaLs8qM8jz
lxMjBVZP0QnWta5tc5zmrQFSuAvqDEJ9zI/CoP08OsHyWrTHcj9H5OIH5zCCJoj5
MGTgnWcAoiPpIF527tlh8y616YlfNY4d8njKUoTbYzQMmIM7cHIAmXUCbV+tlNiK
TrhgxEWfWxWU1Z7HyQH2OZkXLc/Ub5zZctQLeZ4/6zeMwkYBIde04F3ogs6W98ea
x7ScfMRQs+v/CBY1zmdd+QjJXuIT2omFxRLIQF/qNr9dLhQ/1Zx0nJj56F3IxaD0
VWFT3nrzrFxp9KgcYdnv60Tt9J5LQBc8LaI+8UoKikuW+HfFX3F6li0mXTdaUtuo
b7w2V9cDKpiO0A9WD/Fape1mMI9L6YY=
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIIHUTCCBTmgAwIBAgIFF0I0ByAwDQYJKoZIhvcNAQEMBQAwfTELMAkGA1UEBhMC
VVMxHDAaBgNVBAoTE01vemlsbGEgQ29ycG9yYXRpb24xLzAtBgNVBAsTJk1vemls
bGEgQU1PIFByb2R1Y3Rpb24gU2lnbmluZyBTZXJ2aWNlMR8wHQYDVQQDExZyb290
LWNhLXByb2R1Y3Rpb24tYW1vMCIYDzIwMTUwMzE3MDAwMDAwWhgPMjEyNTAzMTkw
MDAwMDBaMIHFMQswCQYDVQQGEwJVUzEcMBoGA1UEChMTTW96aWxsYSBDb3Jwb3Jh
dGlvbjEvMC0GA1UECxMmTW96aWxsYSBBTU8gUHJvZHVjdGlvbiBTaWduaW5nIFNl
cnZpY2UxMTAvBgNVBAMTKHByb2R1Y3Rpb24tc2lnbmluZy1jYS5hZGRvbnMubW96
aWxsYS5vcmcxNDAyBgkqhkiG9w0BCQEWJXNlcnZpY2VzLW9wcythZGRvbnNpZ25p
bmdAbW96aWxsYS5jb20wggIiMA0GCSqGSIb3DQEBAQUAA4ICDwAwggIKAoICAQDC
zDPZthwS4QojvZoZY6XoU4cac5Qp8Zbsw2edSPx+zLwWyL2QZvc0qR3X37m0rGpN
qmBOvXfnm02vwivN1iKLDNuP9kKe5/xhmjyXAguGNyZKwrIAPPsFdjGxZSkr/qjH
byP7BNwT2AzAo1TzIR5iD12j1neNjqB6SPEdxhlLVZ0dx5u+qWtvr+k8IHjIjvKJ
vqIBrn4sr+hTTGeTbmNWfWizRL3oZwM0n3XUMpIvuhSXe15IGWz+6W9SpfMmIIsu
KYgXqyfR9Pbj3oX3xNxJZd3AKUC9/tJI2lF+LHDI7jUAzCs4kWZGICQDPqgPVgOS
Z++wI3q0AVkHhHr9T1h2IdCA5YEv2tG4yplYzWWBumna2P0ef8Ic1hhQiBNVH4T5
uj3TdOee6rxfN/AtkRR7CCs1eikH9HITI6WtNrT2iHLY1YZw0GWTSptmXyzrfZEO
eyLP3uisR+6WDIreOvrPfZWDO2arr1mytfW9SJYv+ktQcUs3d8M7YHzeYxrHPowg
mC5vgHFbXzSnPHBWR1yqwQsIRpnW1g0gQonGTQOxSiaTt6CMdulTxdl1JXQP0+TI
fzzhi4pSt7fZvam4xMg6dRMKAU6Dkf2jK3ZzWL0lqdIPxhzM0nyY418gKq2WNorW
pvyCXfK/RaEQM3rz7f801wRE9yDaIggxkR9F68VGLQIDBlU3o4IBiTCCAYUwDAYD
VR0TBAUwAwEB/zAOBgNVHQ8BAf8EBAMCAQYwFgYDVR0lAQH/BAwwCgYIKwYBBQUH
AwMwHQYDVR0OBBYEFHR8XxSl4qWS47NtBqiFHTZEFx+IMIGoBgNVHSMEgaAwgZ2A
FLO86lh0q+FueCqyq5wjHqhjLJe3oYGBpH8wfTELMAkGA1UEBhMCVVMxHDAaBgNV
BAoTE01vemlsbGEgQ29ycG9yYXRpb24xLzAtBgNVBAsTJk1vemlsbGEgQU1PIFBy
b2R1Y3Rpb24gU2lnbmluZyBTZXJ2aWNlMR8wHQYDVQQDExZyb290LWNhLXByb2R1
Y3Rpb24tYW1vggEBMDMGCWCGSAGG+EIBBAQmFiRodHRwOi8vYWRkb25zLm1vemls
bGEub3JnL2NhL2NybC5wZW0wTgYDVR0eBEcwRaFDMCCCHi5jb250ZW50LXNpZ25h
dHVyZS5tb3ppbGxhLm9yZzAfgh1jb250ZW50LXNpZ25hdHVyZS5tb3ppbGxhLm9y
ZzANBgkqhkiG9w0BAQwFAAOCAgEAEFaxVq63OzCyakgVbjKZiUyUtc6913O+TLBO
DUdst3XQiOia5WJc2cN9FhXPe2kVBSxChBlPwljOt+3hUqbAm7++W5FD3IE+SYcq
B4wVmdXGtxyMrOobrYZV2JqHcQF2Co/ANV2yFYCFTwBMz9Gzo+dK50nRIBK7LK6c
i5z2F9XOEbKRTTPZKceePdo/HpNNdECF+qGNXDWZN++B/739NQJ1HoDQMIDUu6jD
+o0gxjuawYn1Jutylz7FTX6781uu88YFkvyDxPHxCLi6W3D7XfFmJ9a1TVs+FyRm
5THpB3NABudI/mKCwGDuKnd/nEywORC5ndNI0ADrTG5PAPFYRUIzvicrOqjP+03H
MJ4Wnuc8tN7HSG/25OY6srCF3CmetF/QepCPQFNRGBXpk+ULDPemcXj1671Mc76q
iKLe8GrQLEPN7bLL4M0XDTwJE55sBLsvX/5XdHDIYmHDcXtY3NH3BBxBTZH4EZYp
QEBvc7chKTh7oIXWNRl8rXpEFqlWk3aohwUe5yb6qLTroznWprM49O0u1y4PdzGJ
HWwvV/byCBGJTQD3gNyTA/6CYz+ixzCCGW08+SmLaOWz2Vvx5BH7m9Tp7+KXKnta
w74obtG7+d02oqYuCXF5PcadlntXmjhAQIBXVw7mhm8A3nVZv+SzsbbqLuFFqXBt
LWcdh6Y=
-----END CERTIFICATE-----
)PEM";

}

namespace sashfold::ext {

namespace {

std::mutex g_roots_mutex;
std::vector<std::vector<std::uint8_t>> g_test_roots;

std::vector<tls::Certificate> certificates_of(std::string_view pem)
{
    std::vector<tls::Certificate> out;
    for (std::vector<std::uint8_t> const& der : tls::pem_decode(pem)) {
        if (std::optional<tls::Certificate> certificate = tls::parse_certificate(der))
            out.push_back(std::move(*certificate));
    }
    return out;
}

std::vector<tls::Certificate> trusted_roots()
{
    {
        std::lock_guard lock(g_roots_mutex);
        if (!g_test_roots.empty()) {
            std::vector<tls::Certificate> out;
            for (std::vector<std::uint8_t> const& der : g_test_roots) {
                if (std::optional<tls::Certificate> certificate = tls::parse_certificate(der))
                    out.push_back(std::move(*certificate));
            }
            return out;
        }
    }
    return certificates_of(signing_root_pem);
}

std::optional<crypto::HashId> hash_of_oid(std::string_view oid)
{
    if (oid == "1.3.14.3.2.26")
        return crypto::HashId::Sha1;
    if (oid == "2.16.840.1.101.3.4.2.1")
        return crypto::HashId::Sha256;
    if (oid == "2.16.840.1.101.3.4.2.2")
        return crypto::HashId::Sha384;
    if (oid == "2.16.840.1.101.3.4.2.3")
        return crypto::HashId::Sha512;
    return std::nullopt;
}

// How the signer's signature was made: by the algorithm's own name, or —
// where that says only "RSA" or "ECDSA" — with the digest named beside it.
std::optional<tls::SignatureAlgorithm> signature_algorithm(std::string_view oid, crypto::HashId digest)
{
    tls::SignatureAlgorithm algorithm;
    algorithm.oid = std::string(oid);
    algorithm.kind = tls::SignatureKind::RsaPkcs1;
    if (oid == "1.2.840.113549.1.1.1")
        algorithm.hash = digest;
    else if (oid == "1.2.840.113549.1.1.5")
        algorithm.hash = crypto::HashId::Sha1;
    else if (oid == "1.2.840.113549.1.1.11")
        algorithm.hash = crypto::HashId::Sha256;
    else if (oid == "1.2.840.113549.1.1.12")
        algorithm.hash = crypto::HashId::Sha384;
    else if (oid == "1.2.840.113549.1.1.13")
        algorithm.hash = crypto::HashId::Sha512;
    else {
        algorithm.kind = tls::SignatureKind::Ecdsa;
        if (oid == "1.2.840.10045.2.1")
            algorithm.hash = digest;
        else if (oid == "1.2.840.10045.4.3.2")
            algorithm.hash = crypto::HashId::Sha256;
        else if (oid == "1.2.840.10045.4.3.3")
            algorithm.hash = crypto::HashId::Sha384;
        else if (oid == "1.2.840.10045.4.3.4")
            algorithm.hash = crypto::HashId::Sha512;
        else
            return std::nullopt;
    }
    return algorithm;
}

// The first member of an AlgorithmIdentifier: its name.
std::optional<std::string> algorithm_oid(tls::DerElement const& identifier)
{
    tls::DerReader reader(identifier.content);
    std::optional<tls::DerElement> const oid = reader.next(tls::DerType::Oid);
    return oid ? tls::der_oid(*oid) : std::nullopt;
}

struct Signer {
    crypto::HashId digest = crypto::HashId::Sha256;
    std::string signature_oid;
    std::vector<std::uint8_t> serial;
    std::optional<std::vector<std::uint8_t>> signed_attributes; // re-tagged as the SET that was signed
    std::optional<std::vector<std::uint8_t>> message_digest; // the attribute's
    std::vector<std::uint8_t> signature;
};

struct SignedData {
    std::vector<tls::Certificate> certificates;
    std::vector<Signer> signers;
};

// RFC 2315 §9 / RFC 5652 §5: a ContentInfo holding SignedData, its content
// kept apart from it.
std::optional<SignedData> parse_signed_data(std::span<std::uint8_t const> bytes)
{
    tls::DerReader top(bytes);
    std::optional<tls::DerElement> const info = top.next(tls::DerType::Sequence);
    if (!info)
        return std::nullopt;
    tls::DerReader info_reader(info->content);
    std::optional<tls::DerElement> const type = info_reader.next(tls::DerType::Oid);
    if (!type || tls::der_oid(*type) != std::optional<std::string>("1.2.840.113549.1.7.2"))
        return std::nullopt;
    std::optional<tls::DerElement> const wrapped = info_reader.next_context(0);
    if (!wrapped)
        return std::nullopt;
    tls::DerReader wrapped_reader(wrapped->content);
    std::optional<tls::DerElement> const body = wrapped_reader.next(tls::DerType::Sequence);
    if (!body)
        return std::nullopt;
    tls::DerReader reader(body->content);
    if (!reader.next(tls::DerType::Integer) || !reader.next(tls::DerType::Set) || !reader.next(tls::DerType::Sequence))
        return std::nullopt; // version, digestAlgorithms, the (absent) content's type
    SignedData data;
    if (std::optional<tls::DerElement> const certificates = reader.next_context(0)) {
        tls::DerReader each(certificates->content);
        while (!each.at_end()) {
            std::optional<tls::DerElement> const one = each.next();
            if (!one)
                return std::nullopt;
            if (std::optional<tls::Certificate> certificate = tls::parse_certificate(one->whole))
                data.certificates.push_back(std::move(*certificate));
        }
    }
    reader.next_context(1); // revocation lists, if any
    std::optional<tls::DerElement> const signers = reader.next(tls::DerType::Set);
    if (!signers)
        return std::nullopt;
    tls::DerReader each(signers->content);
    while (!each.at_end()) {
        std::optional<tls::DerElement> const info_element = each.next(tls::DerType::Sequence);
        if (!info_element)
            return std::nullopt;
        tls::DerReader signer_reader(info_element->content);
        Signer signer;
        if (!signer_reader.next(tls::DerType::Integer))
            return std::nullopt;
        // Who signed: an issuer's name and a serial number.
        if (std::optional<tls::DerElement> const who = signer_reader.next(tls::DerType::Sequence)) {
            tls::DerReader who_reader(who->content);
            who_reader.next(tls::DerType::Sequence);
            if (std::optional<tls::DerElement> const serial = who_reader.next(tls::DerType::Integer))
                signer.serial.assign(serial->content.begin(), serial->content.end());
        } else if (!signer_reader.next_context(0)) {
            return std::nullopt;
        }
        std::optional<tls::DerElement> const digest = signer_reader.next(tls::DerType::Sequence);
        std::optional<std::string> const digest_oid = digest ? algorithm_oid(*digest) : std::nullopt;
        std::optional<crypto::HashId> const hash = digest_oid ? hash_of_oid(*digest_oid) : std::nullopt;
        if (!hash)
            return std::nullopt;
        signer.digest = *hash;
        if (std::optional<tls::DerElement> const attributes = signer_reader.next_context(0)) {
            // What is signed is the attributes as a SET (RFC 5652 §5.4):
            // the same bytes under that tag.
            std::vector<std::uint8_t> as_set(attributes->whole.begin(), attributes->whole.end());
            as_set[0] = 0x31;
            signer.signed_attributes = std::move(as_set);
            tls::DerReader attribute_reader(attributes->content);
            while (!attribute_reader.at_end()) {
                std::optional<tls::DerElement> const attribute = attribute_reader.next(tls::DerType::Sequence);
                if (!attribute)
                    return std::nullopt;
                tls::DerReader one(attribute->content);
                std::optional<tls::DerElement> const name = one.next(tls::DerType::Oid);
                std::optional<tls::DerElement> const values = one.next(tls::DerType::Set);
                if (!name || !values)
                    return std::nullopt;
                if (tls::der_oid(*name) == std::optional<std::string>("1.2.840.113549.1.9.4")) {
                    tls::DerReader value_reader(values->content);
                    if (std::optional<tls::DerElement> const value = value_reader.next(tls::DerType::OctetString))
                        signer.message_digest = std::vector<std::uint8_t>(value->content.begin(), value->content.end());
                }
            }
        }
        std::optional<tls::DerElement> const algorithm = signer_reader.next(tls::DerType::Sequence);
        std::optional<std::string> const oid = algorithm ? algorithm_oid(*algorithm) : std::nullopt;
        std::optional<tls::DerElement> const signature = signer_reader.next(tls::DerType::OctetString);
        if (!oid || !signature)
            return std::nullopt;
        signer.signature_oid = *oid;
        signer.signature.assign(signature->content.begin(), signature->content.end());
        data.signers.push_back(std::move(signer));
    }
    return data;
}

// A manifest's sections (RFC 822-like lines, a blank line between
// sections, a line beginning with a space continuing the one before): each
// the pairs it holds, names as written.
using Section = std::vector<std::pair<std::string, std::string>>;
std::vector<Section> sections_of(std::string_view text)
{
    std::vector<Section> sections;
    Section current;
    while (!text.empty()) {
        std::size_t const end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (line.empty()) {
            if (!current.empty())
                sections.push_back(std::move(current));
            current.clear();
            continue;
        }
        if (line.front() == ' ' && !current.empty()) {
            current.back().second += line.substr(1);
            continue;
        }
        std::size_t const colon = line.find(": ");
        if (colon == std::string_view::npos)
            continue;
        current.emplace_back(std::string(line.substr(0, colon)), std::string(line.substr(colon + 2)));
    }
    if (!current.empty())
        sections.push_back(std::move(current));
    return sections;
}

std::string const* value_of(Section const& section, std::string_view name)
{
    for (auto const& [key, value] : section) {
        if (key == name)
            return &value;
    }
    return nullptr;
}

// Whether the section's digest of the bytes holds: its SHA-256 where it
// gives one, else its SHA-1; false when it gives neither. `suffix` is what
// follows the algorithm in the name ("-Digest", "-Digest-Manifest").
bool digest_holds(Section const& section, std::string_view suffix, std::span<std::uint8_t const> bytes)
{
    std::string const* written = value_of(section, "SHA256" + std::string(suffix));
    crypto::HashId hash = crypto::HashId::Sha256;
    if (!written) {
        written = value_of(section, "SHA1" + std::string(suffix));
        hash = crypto::HashId::Sha1;
    }
    std::optional<std::vector<std::uint8_t>> const expected = written ? base64_decode(*written) : std::nullopt;
    return expected && *expected == crypto::hash_with(hash, bytes);
}

bool is_signature_file(std::string_view name)
{
    return name == "META-INF/manifest.mf" || name == "META-INF/mozilla.sf" || name == "META-INF/mozilla.rsa";
}

XpiSignature broken(std::string why)
{
    XpiSignature out;
    out.state = Signature::Broken;
    out.problem = std::move(why);
    return out;
}

// The certificate that signed `subject`, among those: one whose name is
// the issuer's and whose key made the signature.
tls::Certificate const* issuer_of(tls::Certificate const& subject, std::vector<tls::Certificate> const& among)
{
    for (tls::Certificate const& candidate : among) {
        if (candidate.subject == subject.issuer
            && tls::verify_signature(candidate.public_key, subject.signature_algorithm, subject.tbs(), subject.signature))
            return &candidate;
    }
    return nullptr;
}

}

void use_xpi_roots(std::vector<std::vector<std::uint8_t>> roots)
{
    std::lock_guard lock(g_roots_mutex);
    g_test_roots = std::move(roots);
}

XpiSignature check_xpi_signature(ZipArchive const& archive)
{
    ZipEntry const* const signature_entry = archive.find("META-INF/mozilla.rsa");
    ZipEntry const* const digest_entry = archive.find("META-INF/mozilla.sf");
    ZipEntry const* const list_entry = archive.find("META-INF/manifest.mf");
    if (!signature_entry && !digest_entry)
        return {};
    if (!signature_entry || !digest_entry || !list_entry)
        return broken("its signature is incomplete");
    std::optional<std::vector<std::uint8_t>> const signature_bytes = archive.read(*signature_entry, 1u << 20);
    std::optional<std::vector<std::uint8_t>> const digest_bytes = archive.read(*digest_entry, 1u << 20);
    std::optional<std::vector<std::uint8_t>> const list_bytes = archive.read(*list_entry, 16u << 20);
    if (!signature_bytes || !digest_bytes || !list_bytes)
        return broken("its signature could not be read");
    std::optional<SignedData> const data = parse_signed_data(*signature_bytes);
    if (!data || data->signers.empty() || data->certificates.empty())
        return broken("its signature could not be read");

    // --- The signature over the digest file, and who made it ----------------------
    tls::Certificate const* signed_by = nullptr;
    for (Signer const& signer : data->signers) {
        std::optional<tls::SignatureAlgorithm> const algorithm = signature_algorithm(signer.signature_oid, signer.digest);
        if (!algorithm)
            continue;
        std::span<std::uint8_t const> signed_bytes = *digest_bytes;
        if (signer.signed_attributes) {
            // The attributes are what is signed, and they hold the digest
            // of the file.
            if (!signer.message_digest || *signer.message_digest != crypto::hash_with(signer.digest, *digest_bytes))
                continue;
            signed_bytes = *signer.signed_attributes;
        }
        for (tls::Certificate const& candidate : data->certificates) {
            if (candidate.serial == signer.serial && tls::verify_signature(candidate.public_key, *algorithm, signed_bytes, signer.signature)) {
                signed_by = &candidate;
                break;
            }
        }
        if (signed_by)
            break;
    }
    if (!signed_by)
        return broken("its signature does not hold");

    // --- From the signer up to a root kept here -----------------------------------
    std::vector<tls::Certificate> const roots = trusted_roots();
    std::vector<tls::Certificate> between = data->certificates;
    for (tls::Certificate& known : certificates_of(signing_intermediates_pem))
        between.push_back(std::move(known));
    tls::Certificate const* at = signed_by;
    bool anchored = false;
    for (int step = 0; step < 4 && !anchored; ++step) {
        if (issuer_of(*at, roots)) {
            anchored = true;
            break;
        }
        tls::Certificate const* const next = issuer_of(*at, between);
        if (!next || next == at || !next->is_ca)
            break;
        at = next;
    }
    if (!anchored)
        return broken("it was not signed under the add-on signing root");

    // --- The digest file names the list; the list names every file ----------------
    std::vector<Section> const digest_sections = sections_of(std::string_view(reinterpret_cast<char const*>(digest_bytes->data()), digest_bytes->size()));
    if (digest_sections.empty() || !digest_holds(digest_sections.front(), "-Digest-Manifest", *list_bytes))
        return broken("its list of files is not the one that was signed");
    std::vector<Section> const listed = sections_of(std::string_view(reinterpret_cast<char const*>(list_bytes->data()), list_bytes->size()));
    std::set<std::string> named;
    for (std::size_t i = 1; i < listed.size(); ++i) {
        std::string const* const name = value_of(listed[i], "Name");
        if (!name)
            continue;
        ZipEntry const* const entry = archive.find(*name);
        std::optional<std::vector<std::uint8_t>> const bytes = entry ? archive.read(*entry, 256u << 20) : std::nullopt;
        if (!bytes)
            return broken("a file its signature names is missing: " + *name);
        if (!digest_holds(listed[i], "-Digest", *bytes))
            return broken("a file was changed after it was signed: " + *name);
        if (!named.insert(entry->name).second)
            return broken("its list of files names one twice: " + *name);
    }
    std::set<std::string> seen;
    for (ZipEntry const& entry : archive.entries()) {
        if (entry.is_directory() || is_signature_file(entry.name))
            continue;
        if (!seen.insert(entry.name).second)
            return broken("it holds a file twice: " + entry.name);
        if (!named.contains(entry.name))
            return broken("it holds a file that was not signed: " + entry.name);
    }

    XpiSignature out;
    out.state = Signature::Verified;
    out.signer = signed_by->subject.common_name;
    return out;
}

}
