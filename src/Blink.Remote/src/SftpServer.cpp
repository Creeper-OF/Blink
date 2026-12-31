#include "Blink/Remote/ShareServer.h"
#include "RemoteInternal.h"

#include <bcrypt.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blink::remote::detail {

namespace {

// ---------------------------------------------------------------------------
// SSH-2 / SFTP v3 Protocol Constants
// ---------------------------------------------------------------------------
constexpr uint8_t kSshMsgDisconnect = 1;
constexpr uint8_t kSshMsgIgnore = 2;
constexpr uint8_t kSshMsgUnimplemented = 3;
constexpr uint8_t kSshMsgDebug = 4;
constexpr uint8_t kSshMsgServiceRequest = 5;
constexpr uint8_t kSshMsgServiceAccept = 6;
constexpr uint8_t kSshMsgKexInit = 20;
constexpr uint8_t kSshMsgNewKeys = 21;
constexpr uint8_t kSshMsgKexEcdhInit = 30;
constexpr uint8_t kSshMsgKexEcdhReply = 31;
constexpr uint8_t kSshMsgUserauthRequest = 50;
constexpr uint8_t kSshMsgUserauthFailure = 51;
constexpr uint8_t kSshMsgUserauthSuccess = 52;
constexpr uint8_t kSshMsgGlobalRequest = 80;
constexpr uint8_t kSshMsgRequestFailure = 82;
constexpr uint8_t kSshMsgChannelOpen = 90;
constexpr uint8_t kSshMsgChannelOpenConfirm = 91;
constexpr uint8_t kSshMsgChannelOpenFailure = 92;
constexpr uint8_t kSshMsgChannelWindowAdjust = 93;
constexpr uint8_t kSshMsgChannelData = 94;
constexpr uint8_t kSshMsgChannelEof = 96;
constexpr uint8_t kSshMsgChannelClose = 97;
constexpr uint8_t kSshMsgChannelRequest = 98;
constexpr uint8_t kSshMsgChannelSuccess = 99;
constexpr uint8_t kSshMsgChannelFailure = 100;

constexpr uint8_t kSftpInit = 1;
constexpr uint8_t kSftpVersion = 2;
constexpr uint8_t kSftpOpen = 3;
constexpr uint8_t kSftpClose = 4;
constexpr uint8_t kSftpRead = 5;
constexpr uint8_t kSftpWrite = 6;
constexpr uint8_t kSftpLstat = 7;
constexpr uint8_t kSftpFstat = 8;
constexpr uint8_t kSftpSetstat = 9;
constexpr uint8_t kSftpFsetstat = 10;
constexpr uint8_t kSftpOpendir = 11;
constexpr uint8_t kSftpReaddir = 12;
constexpr uint8_t kSftpRemove = 13;
constexpr uint8_t kSftpMkdir = 14;
constexpr uint8_t kSftpRmdir = 15;
constexpr uint8_t kSftpRealpath = 16;
constexpr uint8_t kSftpStat = 17;
constexpr uint8_t kSftpRename = 18;
constexpr uint8_t kSftpStatus = 101;
constexpr uint8_t kSftpHandle = 102;
constexpr uint8_t kSftpData = 103;
constexpr uint8_t kSftpName = 104;
constexpr uint8_t kSftpAttrs = 105;

constexpr uint32_t kFxOk = 0;
constexpr uint32_t kFxEof = 1;
constexpr uint32_t kFxNoSuchFile = 2;
constexpr uint32_t kFxPermissionDenied = 3;
constexpr uint32_t kFxFailure = 4;
constexpr uint32_t kFxOpUnsupported = 8;

constexpr uint32_t kFxfRead = 0x00000001u;
constexpr uint32_t kFxfWrite = 0x00000002u;
constexpr uint32_t kFxfAppend = 0x00000004u;
constexpr uint32_t kFxfCreat = 0x00000008u;
constexpr uint32_t kFxfTrunc = 0x00000010u;
constexpr uint32_t kFxfExcl = 0x00000020u;

constexpr uint32_t kAttrSize = 0x00000001u;
constexpr uint32_t kAttrPermissions = 0x00000004u;
constexpr uint32_t kAttrAcmodtime = 0x00000008u;

std::atomic<uint64_t> g_sftp_srv_read_payload_bytes{0};

// ---------------------------------------------------------------------------
// Binary Wire Buffer Helpers (Big-Endian)
// ---------------------------------------------------------------------------
class WireWriter {
public:
    std::vector<uint8_t> buf;

    void PutU8(uint8_t v) { buf.push_back(v); }
    void PutU32(uint32_t v) {
        buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    }
    void PutU64(uint64_t v) {
        PutU32(static_cast<uint32_t>(v >> 32));
        PutU32(static_cast<uint32_t>(v & 0xFFFFFFFFu));
    }
    void PutBytes(const uint8_t* data, size_t len) {
        if (len > 0) buf.insert(buf.end(), data, data + len);
    }
    void PutStr(const std::string& s) {
        PutU32(static_cast<uint32_t>(s.size()));
        PutBytes(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    void PutBlob(const std::vector<uint8_t>& b) {
        PutU32(static_cast<uint32_t>(b.size()));
        PutBytes(b.data(), b.size());
    }
    void PutMpint(const uint8_t* be_bytes, size_t len) {
        size_t start = 0;
        while (start < len && be_bytes[start] == 0) ++start;
        if (start == len) {
            PutU32(0);
            return;
        }
        const bool need_zero = (be_bytes[start] & 0x80u) != 0;
        const size_t body = len - start;
        PutU32(static_cast<uint32_t>(body + (need_zero ? 1 : 0)));
        if (need_zero) PutU8(0);
        PutBytes(be_bytes + start, body);
    }
};

class WireReader {
public:
    WireReader(const uint8_t* data, size_t len) : data_(data), len_(len) {}

    size_t Remaining() const noexcept { return (pos_ <= len_) ? (len_ - pos_) : 0; }

    bool GetU8(uint8_t& out) {
        if (Remaining() < 1) return false;
        out = data_[pos_++];
        return true;
    }
    bool GetU32(uint32_t& out) {
        if (Remaining() < 4) return false;
        out = (static_cast<uint32_t>(data_[pos_]) << 24) |
              (static_cast<uint32_t>(data_[pos_ + 1]) << 16) |
              (static_cast<uint32_t>(data_[pos_ + 2]) << 8) |
              static_cast<uint32_t>(data_[pos_ + 3]);
        pos_ += 4;
        return true;
    }
    bool GetU64(uint64_t& out) {
        uint32_t hi = 0, lo = 0;
        if (!GetU32(hi) || !GetU32(lo)) return false;
        out = (static_cast<uint64_t>(hi) << 32) | lo;
        return true;
    }
    bool GetBytes(size_t n, std::vector<uint8_t>& out) {
        if (Remaining() < n) return false;
        out.assign(data_ + pos_, data_ + pos_ + n);
        pos_ += n;
        return true;
    }
    bool GetStr(std::string& out) {
        uint32_t n = 0;
        if (!GetU32(n) || Remaining() < n) return false;
        out.assign(reinterpret_cast<const char*>(data_ + pos_), n);
        pos_ += n;
        return true;
    }
    bool GetBlob(std::vector<uint8_t>& out) {
        uint32_t n = 0;
        if (!GetU32(n) || Remaining() < n) return false;
        out.assign(data_ + pos_, data_ + pos_ + n);
        pos_ += n;
        return true;
    }
    bool Skip(size_t n) {
        if (Remaining() < n) return false;
        pos_ += n;
        return true;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t len_ = 0;
    size_t pos_ = 0;
};

// ---------------------------------------------------------------------------
// WinCNG Crypto Helpers (SHA-256, HMAC-SHA256, AES-CTR, ECDH P-256, ECDSA P-256)
// ---------------------------------------------------------------------------
bool GenRandomBytes(uint8_t* dst, size_t len) {
    return BCryptGenRandom(nullptr, dst, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

bool Sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = false;
    if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        if (BCryptHashData(h, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0 &&
            BCryptFinishHash(h, out, 32, 0) == 0) {
            ok = true;
        }
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

bool Sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0) return false;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = false;
    if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        if (BCryptHashData(h, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0 &&
            BCryptFinishHash(h, out, 20, 0) == 0) {
            ok = true;
        }
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// ---------------------------------------------------------------------------
// Compact Big-Integer Modular Exponentiation for DH Group 14 (RFC 3526 2048-bit)
// ---------------------------------------------------------------------------
struct BigUint {
    // Little-endian 32-bit limbs
    std::vector<uint32_t> d;

    void Trim() {
        while (!d.empty() && d.back() == 0) d.pop_back();
    }
    static BigUint FromBigEndian(const uint8_t* bytes, size_t len) {
        BigUint r;
        while (len > 0 && *bytes == 0) { ++bytes; --len; }
        r.d.resize((len + 3) / 4, 0);
        for (size_t i = 0; i < len; ++i) {
            const size_t rev = len - 1 - i;
            r.d[rev / 4] |= static_cast<uint32_t>(bytes[i]) << ((rev % 4) * 8);
        }
        r.Trim();
        return r;
    }
    static BigUint FromHex(const char* hex) {
        std::vector<uint8_t> bytes;
        int hi = -1;
        for (const char* p = hex; *p; ++p) {
            int v = -1;
            if (*p >= '0' && *p <= '9') v = *p - '0';
            else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
            else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
            if (v < 0) continue;
            if (hi < 0) hi = v;
            else { bytes.push_back(static_cast<uint8_t>((hi << 4) | v)); hi = -1; }
        }
        return FromBigEndian(bytes.data(), bytes.size());
    }
    std::vector<uint8_t> ToBigEndian() const {
        if (d.empty()) return {0};
        std::vector<uint8_t> out(d.size() * 4, 0);
        for (size_t i = 0; i < d.size(); ++i) {
            const size_t base = (d.size() - 1 - i) * 4;
            out[base] = static_cast<uint8_t>((d[i] >> 24) & 0xFFu);
            out[base + 1] = static_cast<uint8_t>((d[i] >> 16) & 0xFFu);
            out[base + 2] = static_cast<uint8_t>((d[i] >> 8) & 0xFFu);
            out[base + 3] = static_cast<uint8_t>(d[i] & 0xFFu);
        }
        size_t s = 0;
        while (s + 1 < out.size() && out[s] == 0) ++s;
        if (s > 0) out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(s));
        return out;
    }
    size_t BitLen() const {
        if (d.empty()) return 0;
        uint32_t top = d.back();
        size_t b = (d.size() - 1) * 32;
        while (top) { top >>= 1; ++b; }
        return b;
    }
    bool GetBit(size_t idx) const {
        const size_t w = idx / 32;
        if (w >= d.size()) return false;
        return ((d[w] >> (idx % 32)) & 1u) != 0;
    }
};

int CmpBig(const BigUint& a, const BigUint& b) {
    if (a.d.size() != b.d.size()) return (a.d.size() < b.d.size()) ? -1 : 1;
    for (size_t i = a.d.size(); i > 0; --i) {
        if (a.d[i - 1] != b.d[i - 1]) return (a.d[i - 1] < b.d[i - 1]) ? -1 : 1;
    }
    return 0;
}

void SubInPlace(BigUint& a, const BigUint& b) {
    uint64_t borrow = 0;
    for (size_t i = 0; i < a.d.size(); ++i) {
        const uint64_t bv = (i < b.d.size()) ? b.d[i] : 0;
        const uint64_t av = a.d[i];
        const uint64_t sub = bv + borrow;
        if (av >= sub) {
            a.d[i] = static_cast<uint32_t>(av - sub);
            borrow = 0;
        } else {
            a.d[i] = static_cast<uint32_t>((1ULL << 32) + av - sub);
            borrow = 1;
        }
    }
    a.Trim();
}

BigUint MulBig(const BigUint& a, const BigUint& b) {
    BigUint r;
    if (a.d.empty() || b.d.empty()) return r;
    r.d.assign(a.d.size() + b.d.size(), 0);
    for (size_t i = 0; i < a.d.size(); ++i) {
        uint64_t carry = 0;
        for (size_t j = 0; j < b.d.size(); ++j) {
            const uint64_t cur = static_cast<uint64_t>(a.d[i]) * b.d[j] + r.d[i + j] + carry;
            r.d[i + j] = static_cast<uint32_t>(cur & 0xFFFFFFFFu);
            carry = cur >> 32;
        }
        r.d[i + b.d.size()] += static_cast<uint32_t>(carry);
    }
    r.Trim();
    return r;
}

BigUint ModBig(const BigUint& a, const BigUint& m) {
    if (CmpBig(a, m) < 0) return a;
    BigUint rem;
    const size_t bits = a.BitLen();
    for (size_t i = bits; i > 0; --i) {
        // rem = (rem << 1) | bit
        uint32_t carry = a.GetBit(i - 1) ? 1u : 0u;
        for (size_t k = 0; k < rem.d.size(); ++k) {
            const uint32_t next_c = rem.d[k] >> 31;
            rem.d[k] = (rem.d[k] << 1) | carry;
            carry = next_c;
        }
        if (carry) rem.d.push_back(carry);
        if (CmpBig(rem, m) >= 0) SubInPlace(rem, m);
    }
    rem.Trim();
    return rem;
}

BigUint ModPow(const BigUint& base, const BigUint& exp, const BigUint& mod) {
    BigUint res;
    res.d = {1};
    BigUint cur = ModBig(base, mod);
    const size_t bits = exp.BitLen();
    for (size_t i = 0; i < bits; ++i) {
        if (exp.GetBit(i)) {
            res = ModBig(MulBig(res, cur), mod);
        }
        if (i + 1 < bits) {
            cur = ModBig(MulBig(cur, cur), mod);
        }
    }
    return res;
}

const BigUint& DhGroup14Prime() {
    static const BigUint p = BigUint::FromHex(
        "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD1"
        "29024E088A67CC74020BBEA63B139B22514A08798E3404DD"
        "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245"
        "E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
        "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3D"
        "C2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F"
        "83655D23DCA3AD961C62F356208552BB9ED529077096966D"
        "670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
        "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9"
        "DE2BCBF6955817183995497CEA956AE515D2261898FA0510"
        "15728E5A8AACAA68FFFFFFFFFFFFFFFF");
    return p;
}

bool HmacSha256(const uint8_t* key, size_t key_len, const uint8_t* data, size_t data_len, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) {
        return false;
    }
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = false;
    if (BCryptCreateHash(alg, &h, nullptr, 0, const_cast<PUCHAR>(key), static_cast<ULONG>(key_len), 0) == 0) {
        if (BCryptHashData(h, const_cast<PUCHAR>(data), static_cast<ULONG>(data_len), 0) == 0 &&
            BCryptFinishHash(h, out, 32, 0) == 0) {
            ok = true;
        }
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

class AesCtrCipher {
public:
    ~AesCtrCipher() { Reset(); }

    void Reset() {
        if (key_) { BCryptDestroyKey(key_); key_ = nullptr; }
        if (alg_) { BCryptCloseAlgorithmProvider(alg_, 0); alg_ = nullptr; }
        active_ = false;
    }

    bool Init(const std::vector<uint8_t>& key_bytes, const uint8_t iv[16]) {
        Reset();
        if (key_bytes.size() != 16 && key_bytes.size() != 32) return false;
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
        if (BCryptSetProperty(alg_, BCRYPT_CHAINING_MODE,
                              reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
                              static_cast<ULONG>((wcslen(BCRYPT_CHAIN_MODE_ECB) + 1) * sizeof(wchar_t)), 0) != 0) {
            Reset();
            return false;
        }
        if (BCryptGenerateSymmetricKey(alg_, &key_, nullptr, 0,
                                       const_cast<PUCHAR>(key_bytes.data()),
                                       static_cast<ULONG>(key_bytes.size()), 0) != 0) {
            Reset();
            return false;
        }
        std::memcpy(ctr_, iv, 16);
        ks_pos_ = 16;
        active_ = true;
        return true;
    }

    bool IsActive() const noexcept { return active_; }

    bool Process(uint8_t* data, size_t len) {
        if (!active_) return true;
        for (size_t i = 0; i < len; ++i) {
            if (ks_pos_ >= 16) {
                ULONG out_len = 0;
                if (BCryptEncrypt(key_, ctr_, 16, nullptr, nullptr, 0, ks_, 16, &out_len, 0) != 0 || out_len != 16) {
                    return false;
                }
                // Increment 128-bit big-endian counter (RFC 4344)
                for (int b = 15; b >= 0; --b) {
                    if (++ctr_[b] != 0) break;
                }
                ks_pos_ = 0;
            }
            data[i] ^= ks_[ks_pos_++];
        }
        return true;
    }

private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_KEY_HANDLE key_ = nullptr;
    uint8_t ctr_[16]{};
    uint8_t ks_[16]{};
    size_t ks_pos_ = 16;
    bool active_ = false;
};

struct HostKeyPair {
    std::vector<uint8_t> ecdsa_priv_blob;
    std::vector<uint8_t> ecdsa_ssh_pub;
    std::vector<uint8_t> rsa_priv_blob;
    std::vector<uint8_t> rsa_ssh_pub; // str("ssh-rsa") || mpint(e) || mpint(n)
};

std::wstring HostKeyFilePath(const wchar_t* filename) {
    wchar_t buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, buf))) {
        std::wstring dir = std::wstring(buf) + L"\\BlinkV2";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\" + filename;
    }
    return filename;
}

bool LoadOrCreateHostKey(HostKeyPair& out) {
    static std::mutex hk_mu;
    static HostKeyPair cached;
    std::lock_guard<std::mutex> lock(hk_mu);
    if (!cached.rsa_priv_blob.empty() && !cached.rsa_ssh_pub.empty() &&
        !cached.ecdsa_priv_blob.empty() && !cached.ecdsa_ssh_pub.empty()) {
        out = cached;
        return true;
    }

    // 1. RSA-2048 host key (compatible with libssh2 WinCNG, OpenSSH, FileZilla, WinSCP)
    {
        BCRYPT_ALG_HANDLE alg = nullptr;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_RSA_ALGORITHM, nullptr, 0) != 0) return false;
        BCRYPT_KEY_HANDLE key = nullptr;
        const std::wstring path = HostKeyFilePath(L"sftp_host_rsa2048.bin");
        std::vector<uint8_t> file_blob;
        {
            std::ifstream in(path, std::ios::binary);
            if (in) file_blob.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        bool loaded = false;
        if (!file_blob.empty() &&
            BCryptImportKeyPair(alg, nullptr, BCRYPT_RSAPRIVATE_BLOB, &key,
                                file_blob.data(), static_cast<ULONG>(file_blob.size()), 0) == 0) {
            loaded = true;
        }
        if (!loaded) {
            if (BCryptGenerateKeyPair(alg, &key, 2048, 0) != 0 || BCryptFinalizeKeyPair(key, 0) != 0) {
                if (key) BCryptDestroyKey(key);
                BCryptCloseAlgorithmProvider(alg, 0);
                return false;
            }
            ULONG priv_sz = 0;
            if (BCryptExportKey(key, nullptr, BCRYPT_RSAPRIVATE_BLOB, nullptr, 0, &priv_sz, 0) != 0 || priv_sz == 0) {
                BCryptDestroyKey(key);
                BCryptCloseAlgorithmProvider(alg, 0);
                return false;
            }
            file_blob.resize(priv_sz);
            if (BCryptExportKey(key, nullptr, BCRYPT_RSAPRIVATE_BLOB, file_blob.data(), priv_sz, &priv_sz, 0) != 0) {
                BCryptDestroyKey(key);
                BCryptCloseAlgorithmProvider(alg, 0);
                return false;
            }
            std::ofstream out_f(path, std::ios::binary | std::ios::trunc);
            if (out_f) {
                out_f.write(reinterpret_cast<const char*>(file_blob.data()), static_cast<std::streamsize>(file_blob.size()));
            }
        }
        ULONG pub_sz = 0;
        bool ok = false;
        if (BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, nullptr, 0, &pub_sz, 0) == 0 &&
            pub_sz > sizeof(BCRYPT_RSAKEY_BLOB)) {
            std::vector<uint8_t> pub_blob(pub_sz);
            if (BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, pub_blob.data(), pub_sz, &pub_sz, 0) == 0) {
                const auto* hdr = reinterpret_cast<const BCRYPT_RSAKEY_BLOB*>(pub_blob.data());
                if (sizeof(BCRYPT_RSAKEY_BLOB) + hdr->cbPublicExp + hdr->cbModulus <= pub_sz) {
                    const uint8_t* exp_p = pub_blob.data() + sizeof(BCRYPT_RSAKEY_BLOB);
                    const uint8_t* mod_p = exp_p + hdr->cbPublicExp;
                    WireWriter ww;
                    ww.PutStr("ssh-rsa");
                    ww.PutMpint(exp_p, hdr->cbPublicExp);
                    ww.PutMpint(mod_p, hdr->cbModulus);
                    cached.rsa_priv_blob = std::move(file_blob);
                    cached.rsa_ssh_pub = std::move(ww.buf);
                    ok = true;
                }
            }
        }
        BCryptDestroyKey(key);
        BCryptCloseAlgorithmProvider(alg, 0);
        if (!ok) return false;
    }

    // 2. ECDSA P-256 host key (for modern OpenSSH / clients preferring ECDSA)
    {
        BCRYPT_ALG_HANDLE alg = nullptr;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) != 0) return false;
        BCRYPT_KEY_HANDLE key = nullptr;
        const std::wstring path = HostKeyFilePath(L"sftp_host_ecdsa_p256.bin");
        std::vector<uint8_t> file_blob;
        {
            std::ifstream in(path, std::ios::binary);
            if (in) file_blob.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        bool loaded = false;
        if (!file_blob.empty() &&
            BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPRIVATE_BLOB, &key,
                                file_blob.data(), static_cast<ULONG>(file_blob.size()), 0) == 0) {
            loaded = true;
        }
        if (!loaded) {
            if (BCryptGenerateKeyPair(alg, &key, 256, 0) != 0 || BCryptFinalizeKeyPair(key, 0) != 0) {
                if (key) BCryptDestroyKey(key);
                BCryptCloseAlgorithmProvider(alg, 0);
                return false;
            }
            ULONG priv_sz = 0;
            if (BCryptExportKey(key, nullptr, BCRYPT_ECCPRIVATE_BLOB, nullptr, 0, &priv_sz, 0) != 0 || priv_sz == 0) {
                BCryptDestroyKey(key);
                BCryptCloseAlgorithmProvider(alg, 0);
                return false;
            }
            file_blob.resize(priv_sz);
            if (BCryptExportKey(key, nullptr, BCRYPT_ECCPRIVATE_BLOB, file_blob.data(), priv_sz, &priv_sz, 0) != 0) {
                BCryptDestroyKey(key);
                BCryptCloseAlgorithmProvider(alg, 0);
                return false;
            }
            std::ofstream out_f(path, std::ios::binary | std::ios::trunc);
            if (out_f) {
                out_f.write(reinterpret_cast<const char*>(file_blob.data()), static_cast<std::streamsize>(file_blob.size()));
            }
        }
        ULONG pub_sz = 0;
        bool ok = false;
        if (BCryptExportKey(key, nullptr, BCRYPT_ECCPUBLIC_BLOB, nullptr, 0, &pub_sz, 0) == 0 &&
            pub_sz >= sizeof(BCRYPT_ECCKEY_BLOB) + 64) {
            std::vector<uint8_t> pub_blob(pub_sz);
            if (BCryptExportKey(key, nullptr, BCRYPT_ECCPUBLIC_BLOB, pub_blob.data(), pub_sz, &pub_sz, 0) == 0) {
                std::vector<uint8_t> q(65);
                q[0] = 0x04;
                std::memcpy(q.data() + 1, pub_blob.data() + sizeof(BCRYPT_ECCKEY_BLOB), 64);
                WireWriter ww;
                ww.PutStr("ecdsa-sha2-nistp256");
                ww.PutStr("nistp256");
                ww.PutBlob(q);
                cached.ecdsa_priv_blob = std::move(file_blob);
                cached.ecdsa_ssh_pub = std::move(ww.buf);
                ok = true;
            }
        }
        BCryptDestroyKey(key);
        BCryptCloseAlgorithmProvider(alg, 0);
        if (!ok) return false;
    }

    out = cached;
    return true;
}

bool SignHostHashSsh(const HostKeyPair& hk, const std::string& hk_alg,
                     const uint8_t exchange_hash[32], std::vector<uint8_t>& out_ssh_sig) {
    if (hk_alg == "ecdsa-sha2-nistp256") {
        uint8_t digest[32]{};
        if (!Sha256(exchange_hash, 32, digest)) return false;
        BCRYPT_ALG_HANDLE alg = nullptr;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) != 0) return false;
        BCRYPT_KEY_HANDLE key = nullptr;
        bool ok = false;
        if (BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPRIVATE_BLOB, &key,
                                const_cast<PUCHAR>(hk.ecdsa_priv_blob.data()),
                                static_cast<ULONG>(hk.ecdsa_priv_blob.size()), 0) == 0) {
            uint8_t raw_sig[64]{};
            ULONG out_len = 0;
            if (BCryptSignHash(key, nullptr, digest, 32, raw_sig, sizeof(raw_sig), &out_len, 0) == 0 && out_len == 64) {
                WireWriter rs;
                rs.PutMpint(raw_sig, 32);
                rs.PutMpint(raw_sig + 32, 32);
                WireWriter sig;
                sig.PutStr("ecdsa-sha2-nistp256");
                sig.PutBlob(rs.buf);
                out_ssh_sig = std::move(sig.buf);
                ok = true;
            }
            BCryptDestroyKey(key);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
        return ok;
    }

    // rsa-sha2-256 or ssh-rsa (SHA-1)
    const bool use_sha256 = (hk_alg == "rsa-sha2-256");
    uint8_t digest[32]{};
    ULONG digest_len = 0;
    if (use_sha256) {
        if (!Sha256(exchange_hash, 32, digest)) return false;
        digest_len = 32;
    } else {
        if (!Sha1(exchange_hash, 32, digest)) return false;
        digest_len = 20;
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_RSA_ALGORITHM, nullptr, 0) != 0) return false;
    BCRYPT_KEY_HANDLE key = nullptr;
    bool ok = false;
    if (BCryptImportKeyPair(alg, nullptr, BCRYPT_RSAPRIVATE_BLOB, &key,
                            const_cast<PUCHAR>(hk.rsa_priv_blob.data()),
                            static_cast<ULONG>(hk.rsa_priv_blob.size()), 0) == 0) {
        BCRYPT_PKCS1_PADDING_INFO pi{};
        pi.pszAlgId = use_sha256 ? BCRYPT_SHA256_ALGORITHM : BCRYPT_SHA1_ALGORITHM;
        ULONG sig_len = 0;
        if (BCryptSignHash(key, &pi, digest, digest_len, nullptr, 0, &sig_len, BCRYPT_PAD_PKCS1) == 0 && sig_len > 0) {
            std::vector<uint8_t> raw_sig(sig_len);
            if (BCryptSignHash(key, &pi, digest, digest_len, raw_sig.data(), sig_len, &sig_len, BCRYPT_PAD_PKCS1) == 0) {
                raw_sig.resize(sig_len);
                WireWriter sig;
                sig.PutStr(hk_alg);
                sig.PutBlob(raw_sig);
                out_ssh_sig = std::move(sig.buf);
                ok = true;
            }
        }
        BCryptDestroyKey(key);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

bool ComputeEcdhP256(const std::vector<uint8_t>& client_q,
                     std::vector<uint8_t>& out_server_q,
                     std::vector<uint8_t>& out_shared_be) {
    if (client_q.size() != 65 || client_q[0] != 0x04) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0) != 0) return false;

    bool ok = false;
    for (int attempt = 0; attempt < 8 && !ok; ++attempt) {
        BCRYPT_KEY_HANDLE srv_key = nullptr;
        BCRYPT_KEY_HANDLE cli_key = nullptr;
        BCRYPT_SECRET_HANDLE secret = nullptr;
        if (BCryptGenerateKeyPair(alg, &srv_key, 256, 0) == 0 && BCryptFinalizeKeyPair(srv_key, 0) == 0) {
            ULONG pub_sz = 0;
            if (BCryptExportKey(srv_key, nullptr, BCRYPT_ECCPUBLIC_BLOB, nullptr, 0, &pub_sz, 0) == 0 &&
                pub_sz >= sizeof(BCRYPT_ECCKEY_BLOB) + 64) {
                std::vector<uint8_t> pub_blob(pub_sz);
                if (BCryptExportKey(srv_key, nullptr, BCRYPT_ECCPUBLIC_BLOB, pub_blob.data(), pub_sz, &pub_sz, 0) == 0) {
                    out_server_q.resize(65);
                    out_server_q[0] = 0x04;
                    std::memcpy(out_server_q.data() + 1, pub_blob.data() + sizeof(BCRYPT_ECCKEY_BLOB), 64);

                    std::vector<uint8_t> cli_blob(sizeof(BCRYPT_ECCKEY_BLOB) + 64);
                    auto* hdr = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(cli_blob.data());
                    hdr->dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
                    hdr->cbKey = 32;
                    std::memcpy(cli_blob.data() + sizeof(BCRYPT_ECCKEY_BLOB), client_q.data() + 1, 64);

                    if (BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &cli_key,
                                            cli_blob.data(), static_cast<ULONG>(cli_blob.size()), 0) == 0 &&
                        BCryptSecretAgreement(srv_key, cli_key, &secret, 0) == 0) {
                        uint8_t raw_le[32]{};
                        ULONG derived_len = 0;
                        if (BCryptDeriveKey(secret, BCRYPT_KDF_RAW_SECRET, nullptr, raw_le, sizeof(raw_le), &derived_len, 0) == 0 &&
                            derived_len == 32) {
                            // WinCNG BCRYPT_KDF_RAW_SECRET returns X coordinate in little-endian order; reverse to big-endian!
                            // Skip the 1/256 case where MSB == 0x00 to avoid libssh2 1.11.1 WinCNG's leading-zero mpint bug.
                            if (raw_le[31] != 0x00) {
                                out_shared_be.assign(raw_le, raw_le + 32);
                                std::reverse(out_shared_be.begin(), out_shared_be.end());
                                ok = true;
                            }
                        }
                    }
                }
            }
        }
        if (secret) BCryptDestroySecret(secret);
        if (cli_key) BCryptDestroyKey(cli_key);
        if (srv_key) BCryptDestroyKey(srv_key);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

std::vector<uint8_t> DeriveSshKey(const std::vector<uint8_t>& k_mpint,
                                  const uint8_t h[32],
                                  char letter,
                                  const uint8_t session_id[32],
                                  size_t needed_len) {
    std::vector<uint8_t> out;
    uint8_t block[32]{};
    {
        std::vector<uint8_t> seed;
        seed.insert(seed.end(), k_mpint.begin(), k_mpint.end());
        seed.insert(seed.end(), h, h + 32);
        seed.push_back(static_cast<uint8_t>(letter));
        seed.insert(seed.end(), session_id, session_id + 32);
        Sha256(seed.data(), seed.size(), block);
        out.insert(out.end(), block, block + 32);
    }
    while (out.size() < needed_len) {
        std::vector<uint8_t> seed;
        seed.insert(seed.end(), k_mpint.begin(), k_mpint.end());
        seed.insert(seed.end(), h, h + 32);
        seed.insert(seed.end(), out.begin(), out.end());
        Sha256(seed.data(), seed.size(), block);
        out.insert(out.end(), block, block + 32);
    }
    out.resize(needed_len);
    return out;
}

// ---------------------------------------------------------------------------
// Virtual Path Resolution & File Attribute Helpers
// ---------------------------------------------------------------------------
std::wstring NormalizeSftpVPath(const std::wstring& raw) {
    std::wstring s = raw;
    for (wchar_t& ch : s) if (ch == L'\\') ch = L'/';
    std::vector<std::wstring> segs;
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t nxt = s.find(L'/', pos);
        const std::wstring seg = (nxt == std::wstring::npos) ? s.substr(pos) : s.substr(pos, nxt - pos);
        if (seg == L"..") {
            if (!segs.empty()) segs.pop_back();
        } else if (!seg.empty() && seg != L".") {
            segs.push_back(seg);
        }
        if (nxt == std::wstring::npos) break;
        pos = nxt + 1;
    }
    if (segs.empty()) return L"/";
    std::wstring out;
    for (const auto& seg : segs) out += L"/" + seg;
    return out;
}

bool ResolveSftpPath(const ShareConfig& cfg, const std::wstring& vpath,
                     std::wstring& out_local, ShareItem* out_share = nullptr) {
    const std::wstring norm = NormalizeSftpVPath(vpath);
    if (norm == L"/") return false;
    const std::wstring p = norm.substr(1);
    const size_t sl = p.find(L'/');
    const std::wstring alias = (sl == std::wstring::npos) ? p : p.substr(0, sl);
    const std::wstring rel = (sl == std::wstring::npos) ? L"" : p.substr(sl + 1);

    const ShareItem* found = nullptr;
    for (const auto& sh : cfg.shares) {
        if (sh.enabled && _wcsicmp(sh.alias.c_str(), alias.c_str()) == 0) {
            found = &sh;
            break;
        }
    }
    if (!found) return false;

    std::wstring clean_rel;
    size_t pos = 0;
    while (pos < rel.size()) {
        const size_t nxt = rel.find(L'/', pos);
        const std::wstring seg = (nxt == std::wstring::npos) ? rel.substr(pos) : rel.substr(pos, nxt - pos);
        if (seg == L".." || seg == L"." || seg.find(L'\\') != std::wstring::npos) return false;
        if (!seg.empty()) {
            if (!clean_rel.empty()) clean_rel.push_back(L'\\');
            clean_rel += seg;
        }
        if (nxt == std::wstring::npos) break;
        pos = nxt + 1;
    }

    std::wstring base = found->local_path;
    if (base.size() > 3 && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
    out_local = clean_rel.empty() ? base : ((base.back() == L'\\') ? (base + clean_rel) : (base + L"\\" + clean_rel));
    if (out_share) *out_share = *found;
    return true;
}

uint32_t FileTimeToUnixSec(const FILETIME& ft) {
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr uint64_t kEpochDiff = 116444736000000000ULL;
    if (ticks <= kEpochDiff) return 0;
    return static_cast<uint32_t>((ticks - kEpochDiff) / 10000000ULL);
}

void WriteSftpAttrs(WireWriter& w, bool is_dir, uint64_t size_bytes, uint32_t mtime, bool read_only) {
    w.PutU32(kAttrSize | kAttrPermissions | kAttrAcmodtime);
    w.PutU64(is_dir ? 0ULL : size_bytes);
    const uint32_t perm = is_dir
        ? (0040000u | (read_only ? 0555u : 0755u))
        : (0100000u | (read_only ? 0444u : 0644u));
    w.PutU32(perm);
    w.PutU32(mtime);
    w.PutU32(mtime);
}

bool StatLocalPath(const std::wstring& local_path, bool& is_dir, uint64_t& size_bytes, uint32_t& mtime) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(local_path.c_str(), GetFileExInfoStandard, &fad)) return false;
    is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    size_bytes = is_dir ? 0ULL : ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
    mtime = FileTimeToUnixSec(fad.ftLastWriteTime);
    return true;
}

std::string NegotiateAlg(const std::string& client_list, const std::vector<std::string>& server_algs) {
    // RFC 4253 §7.1: MUST choose the first algorithm on the CLIENT's list that is also on the server's list!
    size_t pos = 0;
    while (pos < client_list.size()) {
        const size_t comma = client_list.find(',', pos);
        const std::string tok = (comma == std::string::npos)
            ? client_list.substr(pos)
            : client_list.substr(pos, comma - pos);
        for (const auto& sa : server_algs) {
            if (tok == sa) return sa;
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Per-Connection SSH-2 + SFTP v3 Session
// ---------------------------------------------------------------------------
struct SftpDirEntry {
    std::wstring name;
    bool is_dir = false;
    uint64_t size_bytes = 0;
    uint32_t mtime = 0;
    bool read_only = false;
};

struct SftpHandle {
    bool is_dir = false;
    HANDLE file = INVALID_HANDLE_VALUE;
    std::wstring local_path;
    bool read_only = false;
    std::vector<SftpDirEntry> dir_entries;
    size_t dir_pos = 0;
};

class SshSftpSession {
public:
    SshSftpSession(SOCKET sock, ShareConfig cfg, HostKeyPair hk)
        : sock_(sock), cfg_(std::move(cfg)), hk_(std::move(hk)) {}

    ~SshSftpSession() {
        for (auto& kv : handles_) {
            if (kv.second.file != INVALID_HANDLE_VALUE) {
                CloseHandle(kv.second.file);
            }
        }
        if (sock_ != INVALID_SOCKET) closesocket(sock_);
    }

    void Run() {
        DWORD timeout_ms = 60000;
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        BOOL nodelay = TRUE;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

        if (!ExchangeVersion()) return;
        if (!RunKeyExchange()) return;
        if (!RunAuthAndChannelLoop()) return;
    }

private:
    bool SendAll(const uint8_t* data, size_t len) {
        size_t sent = 0;
        while (sent < len) {
            const int n = send(sock_, reinterpret_cast<const char*>(data + sent),
                               static_cast<int>(std::min<size_t>(len - sent, 65536)), 0);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    bool RecvAll(uint8_t* dst, size_t len) {
        size_t got = 0;
        while (got < len) {
            const int n = recv(sock_, reinterpret_cast<char*>(dst + got),
                               static_cast<int>(std::min<size_t>(len - got, 65536)), 0);
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
        }
        return true;
    }

    bool ExchangeVersion() {
        srv_ver_ = "SSH-2.0-BlinkSFTP_2.0";
        const std::string banner = srv_ver_ + "\r\n";
        if (!SendAll(reinterpret_cast<const uint8_t*>(banner.data()), banner.size())) return false;

        std::string line;
        char ch = 0;
        for (int tries = 0; tries < 8; ++tries) {
            line.clear();
            while (line.size() < 255) {
                if (!RecvAll(reinterpret_cast<uint8_t*>(&ch), 1)) return false;
                if (ch == '\n') break;
                if (ch != '\r') line.push_back(ch);
            }
            if (line.rfind("SSH-", 0) == 0) {
                cli_ver_ = line;
                return true;
            }
        }
        return false;
    }

    bool SendPacket(const std::vector<uint8_t>& payload) {
        const size_t blk = tx_cipher_.IsActive() ? 16 : 8;
        size_t pad_len = blk - ((5 + payload.size()) % blk);
        if (pad_len < 4) pad_len += blk;
        const uint32_t pkt_len = static_cast<uint32_t>(1 + payload.size() + pad_len);

        const bool do_mac = !tx_mac_key_.empty();
        const size_t body_wire_len = 4 + static_cast<size_t>(pkt_len);
        std::vector<uint8_t> pkt(body_wire_len + (do_mac ? 32 : 0));
        pkt[0] = static_cast<uint8_t>((pkt_len >> 24) & 0xFFu);
        pkt[1] = static_cast<uint8_t>((pkt_len >> 16) & 0xFFu);
        pkt[2] = static_cast<uint8_t>((pkt_len >> 8) & 0xFFu);
        pkt[3] = static_cast<uint8_t>(pkt_len & 0xFFu);
        pkt[4] = static_cast<uint8_t>(pad_len);
        if (!payload.empty()) std::memcpy(pkt.data() + 5, payload.data(), payload.size());
        GenRandomBytes(pkt.data() + 5 + payload.size(), pad_len);

        uint8_t mac[32]{};
        if (do_mac) {
            std::vector<uint8_t> mac_in(4 + body_wire_len);
            mac_in[0] = static_cast<uint8_t>((tx_seq_ >> 24) & 0xFFu);
            mac_in[1] = static_cast<uint8_t>((tx_seq_ >> 16) & 0xFFu);
            mac_in[2] = static_cast<uint8_t>((tx_seq_ >> 8) & 0xFFu);
            mac_in[3] = static_cast<uint8_t>(tx_seq_ & 0xFFu);
            std::memcpy(mac_in.data() + 4, pkt.data(), body_wire_len);
            if (!HmacSha256(tx_mac_key_.data(), tx_mac_key_.size(), mac_in.data(), mac_in.size(), mac)) return false;
        }

        if (tx_cipher_.IsActive()) {
            if (!tx_cipher_.Process(pkt.data(), body_wire_len)) return false;
        }
        if (do_mac) {
            std::memcpy(pkt.data() + body_wire_len, mac, 32);
        }
        ++tx_seq_;

        return SendAll(pkt.data(), pkt.size());
    }

    bool RecvPacket(std::vector<uint8_t>& out_payload) {
        for (;;) {
            const size_t blk = rx_cipher_.IsActive() ? 16 : 8;
            std::vector<uint8_t> head(blk);
            if (!RecvAll(head.data(), blk)) return false;
            if (rx_cipher_.IsActive()) {
                if (!rx_cipher_.Process(head.data(), blk)) return false;
            }
            const uint32_t pkt_len = (static_cast<uint32_t>(head[0]) << 24) |
                                     (static_cast<uint32_t>(head[1]) << 16) |
                                     (static_cast<uint32_t>(head[2]) << 8) |
                                     static_cast<uint32_t>(head[3]);
            if (pkt_len < 2 || pkt_len > 512 * 1024 || (4 + pkt_len) < blk || ((4 + pkt_len) % blk) != 0) {
                return false;
            }
            std::vector<uint8_t> full(4 + pkt_len);
            std::memcpy(full.data(), head.data(), blk);
            const size_t rem = full.size() - blk;
            if (rem > 0) {
                if (!RecvAll(full.data() + blk, rem)) return false;
                if (rx_cipher_.IsActive()) {
                    if (!rx_cipher_.Process(full.data() + blk, rem)) return false;
                }
            }
            if (!rx_mac_key_.empty()) {
                uint8_t rx_mac[32]{};
                if (!RecvAll(rx_mac, 32)) return false;
                std::vector<uint8_t> mac_in(4 + full.size());
                mac_in[0] = static_cast<uint8_t>((rx_seq_ >> 24) & 0xFFu);
                mac_in[1] = static_cast<uint8_t>((rx_seq_ >> 16) & 0xFFu);
                mac_in[2] = static_cast<uint8_t>((rx_seq_ >> 8) & 0xFFu);
                mac_in[3] = static_cast<uint8_t>(rx_seq_ & 0xFFu);
                std::memcpy(mac_in.data() + 4, full.data(), full.size());
                uint8_t expected[32]{};
                if (!HmacSha256(rx_mac_key_.data(), rx_mac_key_.size(), mac_in.data(), mac_in.size(), expected)) {
                    return false;
                }
                if (std::memcmp(rx_mac, expected, 32) != 0) return false;
            }
            ++rx_seq_;

            const uint8_t pad_len = full[4];
            if (static_cast<size_t>(pad_len) + 1 > pkt_len) return false;
            const size_t pay_len = pkt_len - 1 - pad_len;
            out_payload.assign(full.data() + 5, full.data() + 5 + pay_len);
            if (out_payload.empty()) return false;

            const uint8_t msg = out_payload[0];
            if (msg == kSshMsgIgnore || msg == kSshMsgDebug) continue;
            if (msg == kSshMsgDisconnect) return false;
            return true;
        }
    }

    bool RunKeyExchange(const std::vector<uint8_t>* pre_received_client_kex = nullptr) {
        // Send server KEXINIT (encrypted with active session cipher during in-session rekey)
        WireWriter s_kex;
        s_kex.PutU8(kSshMsgKexInit);
        uint8_t cookie[16]{};
        GenRandomBytes(cookie, 16);
        s_kex.PutBytes(cookie, 16);
        s_kex.PutStr("ecdh-sha2-nistp256,diffie-hellman-group14-sha256");
        s_kex.PutStr("rsa-sha2-256,ssh-rsa,ecdsa-sha2-nistp256");
        s_kex.PutStr("aes128-ctr,aes256-ctr");
        s_kex.PutStr("aes128-ctr,aes256-ctr");
        s_kex.PutStr("hmac-sha2-256");
        s_kex.PutStr("hmac-sha2-256");
        s_kex.PutStr("none");
        s_kex.PutStr("none");
        s_kex.PutStr("");
        s_kex.PutStr("");
        s_kex.PutU8(0);  // first_kex_packet_follows = FALSE
        s_kex.PutU32(0); // reserved
        if (!SendPacket(s_kex.buf)) return false;

        // Receive client KEXINIT (or consume pre-received KEXINIT during in-session rekey)
        std::vector<uint8_t> c_kex;
        if (pre_received_client_kex) {
            c_kex = *pre_received_client_kex;
        } else {
            if (!RecvPacket(c_kex)) return false;
        }
        if (c_kex.empty() || c_kex[0] != kSshMsgKexInit) return false;
        WireReader kr(c_kex.data() + 1, c_kex.size() - 1);
        if (!kr.Skip(16)) return false;
        std::string c_kex_algs, c_hk_algs, c_enc_c2s, c_enc_s2c, c_mac_c2s, c_mac_s2c;
        std::string c_comp_c2s, c_comp_s2c, c_lang_c2s, c_lang_s2c;
        uint8_t first_kex_follows = 0;
        if (!kr.GetStr(c_kex_algs) || !kr.GetStr(c_hk_algs) ||
            !kr.GetStr(c_enc_c2s) || !kr.GetStr(c_enc_s2c) ||
            !kr.GetStr(c_mac_c2s) || !kr.GetStr(c_mac_s2c) ||
            !kr.GetStr(c_comp_c2s) || !kr.GetStr(c_comp_s2c) ||
            !kr.GetStr(c_lang_c2s) || !kr.GetStr(c_lang_s2c) ||
            !kr.GetU8(first_kex_follows)) {
            return false;
        }
        const std::string chosen_kex = NegotiateAlg(c_kex_algs, {"ecdh-sha2-nistp256", "diffie-hellman-group14-sha256"});
        const std::string chosen_hk = NegotiateAlg(c_hk_algs, {"rsa-sha2-256", "ssh-rsa", "ecdsa-sha2-nistp256"});
        const std::string chosen_c2s = NegotiateAlg(c_enc_c2s, {"aes128-ctr", "aes256-ctr"});
        const std::string chosen_s2c = NegotiateAlg(c_enc_s2c, {"aes128-ctr", "aes256-ctr"});
        const std::string chosen_mc2s = NegotiateAlg(c_mac_c2s, {"hmac-sha2-256"});
        const std::string chosen_ms2c = NegotiateAlg(c_mac_s2c, {"hmac-sha2-256"});
        if (chosen_kex.empty() || chosen_hk.empty() || chosen_c2s.empty() ||
            chosen_s2c.empty() || chosen_mc2s.empty() || chosen_ms2c.empty()) {
            return false;
        }

        // RFC 4253 §7.1: discard guessed KEX packet if client set first_kex_packet_follows with non-matching primary alg
        if (first_kex_follows != 0) {
            auto first_tok = [](const std::string& lst) {
                const size_t c = lst.find(',');
                return (c == std::string::npos) ? lst : lst.substr(0, c);
            };
            if (first_tok(c_kex_algs) != chosen_kex || first_tok(c_hk_algs) != chosen_hk) {
                std::vector<uint8_t> discarded;
                if (!RecvPacket(discarded)) return false;
            }
        }

        const std::vector<uint8_t>& active_pub =
            (chosen_hk == "ecdsa-sha2-nistp256") ? hk_.ecdsa_ssh_pub : hk_.rsa_ssh_pub;

        // Receive client KEX INIT (30 = KEXDH_INIT / KEX_ECDH_INIT)
        std::vector<uint8_t> kex_init_msg;
        if (!RecvPacket(kex_init_msg) || kex_init_msg.empty() || kex_init_msg[0] != kSshMsgKexEcdhInit) return false;
        WireReader er(kex_init_msg.data() + 1, kex_init_msg.size() - 1);

        WireWriter k_mpint;
        WireWriter h_in;
        h_in.PutStr(cli_ver_);
        h_in.PutStr(srv_ver_);
        h_in.PutBlob(c_kex);
        h_in.PutBlob(s_kex.buf);
        h_in.PutBlob(active_pub);

        std::vector<uint8_t> srv_ephem_field; // Q_S blob (ECDH) or f mpint bytes (DH)
        bool is_ecdh = (chosen_kex == "ecdh-sha2-nistp256");
        if (is_ecdh) {
            std::vector<uint8_t> q_c, q_s, shared_be;
            if (!er.GetBlob(q_c)) return false;
            if (!ComputeEcdhP256(q_c, q_s, shared_be)) return false;
            k_mpint.PutMpint(shared_be.data(), shared_be.size());
            h_in.PutBlob(q_c);
            h_in.PutBlob(q_s);
            srv_ephem_field = std::move(q_s);
        } else {
            // diffie-hellman-group14-sha256 (RFC 3526 2048-bit MODP)
            std::vector<uint8_t> e_raw;
            if (!er.GetBlob(e_raw) || e_raw.empty()) return false;
            const BigUint e_val = BigUint::FromBigEndian(e_raw.data(), e_raw.size());
            const BigUint& p_mod = DhGroup14Prime();
            uint8_t y_bytes[32]{};
            if (!GenRandomBytes(y_bytes, sizeof(y_bytes))) return false;
            y_bytes[0] |= 0x80u;
            const BigUint y_exp = BigUint::FromBigEndian(y_bytes, sizeof(y_bytes));
            BigUint g_val;
            g_val.d = {2};
            const BigUint f_val = ModPow(g_val, y_exp, p_mod);
            const BigUint k_val = ModPow(e_val, y_exp, p_mod);

            const auto f_be = f_val.ToBigEndian();
            const auto k_be = k_val.ToBigEndian();
            k_mpint.PutMpint(k_be.data(), k_be.size());

            // Encode e and f as SSH mpint in H
            h_in.PutMpint(e_raw.data(), e_raw.size());
            h_in.PutMpint(f_be.data(), f_be.size());
            srv_ephem_field = f_be;
        }
        h_in.PutBytes(k_mpint.buf.data(), k_mpint.buf.size());

        uint8_t h_hash[32]{};
        if (!Sha256(h_in.buf.data(), h_in.buf.size(), h_hash)) return false;
        if (!has_session_id_) {
            std::memcpy(session_id_, h_hash, 32);
            has_session_id_ = true;
        }

        std::vector<uint8_t> sig;
        if (!SignHostHashSsh(hk_, chosen_hk, h_hash, sig)) return false;

        WireWriter reply;
        reply.PutU8(kSshMsgKexEcdhReply);
        reply.PutBlob(active_pub);
        if (is_ecdh) reply.PutBlob(srv_ephem_field);
        else reply.PutMpint(srv_ephem_field.data(), srv_ephem_field.size());
        reply.PutBlob(sig);
        if (!SendPacket(reply.buf)) return false;

        // Send NEWKEYS
        WireWriter nk;
        nk.PutU8(kSshMsgNewKeys);
        if (!SendPacket(nk.buf)) return false;

        // Receive client NEWKEYS
        std::vector<uint8_t> c_nk;
        if (!RecvPacket(c_nk) || c_nk.empty() || c_nk[0] != kSshMsgNewKeys) return false;

        // Activate derived session keys
        const size_t c2s_klen = (chosen_c2s == "aes256-ctr") ? 32 : 16;
        const size_t s2c_klen = (chosen_s2c == "aes256-ctr") ? 32 : 16;
        const auto iv_c2s = DeriveSshKey(k_mpint.buf, h_hash, 'A', session_id_, 16);
        const auto iv_s2c = DeriveSshKey(k_mpint.buf, h_hash, 'B', session_id_, 16);
        const auto key_c2s = DeriveSshKey(k_mpint.buf, h_hash, 'C', session_id_, c2s_klen);
        const auto key_s2c = DeriveSshKey(k_mpint.buf, h_hash, 'D', session_id_, s2c_klen);
        rx_mac_key_ = DeriveSshKey(k_mpint.buf, h_hash, 'E', session_id_, 32);
        tx_mac_key_ = DeriveSshKey(k_mpint.buf, h_hash, 'F', session_id_, 32);

        return rx_cipher_.Init(key_c2s, iv_c2s.data()) && tx_cipher_.Init(key_s2c, iv_s2c.data());
    }

    bool RunAuthAndChannelLoop() {
        bool authed = false;
        bool chan_open = false;
        bool sftp_ready = false;
        uint32_t cli_chan_id = 0;
        uint32_t cli_max_pkt = 32768;
        uint32_t rx_window = 2u * 1024u * 1024u;
        std::vector<uint8_t> sftp_rx_buf;

        std::vector<uint8_t> pay;
        while (RecvPacket(pay)) {
            const uint8_t msg = pay[0];
            WireReader r(pay.data() + 1, pay.size() - 1);

            if (msg == kSshMsgServiceRequest) {
                std::string svc;
                if (!r.GetStr(svc)) return false;
                if (svc == "ssh-userauth") {
                    WireWriter w;
                    w.PutU8(kSshMsgServiceAccept);
                    w.PutStr("ssh-userauth");
                    if (!SendPacket(w.buf)) return false;
                } else {
                    return false;
                }
            } else if (msg == kSshMsgUserauthRequest) {
                std::string user, svc, method;
                if (!r.GetStr(user) || !r.GetStr(svc) || !r.GetStr(method)) return false;
                bool ok = false;
                if (!cfg_.require_auth) {
                    ok = (method == "none" || method == "password");
                } else if (method == "password") {
                    uint8_t change_pw = 0;
                    std::string pass;
                    if (r.GetU8(change_pw) && r.GetStr(pass)) {
                        ok = (user == WideToUtf8(cfg_.username) && pass == WideToUtf8(cfg_.password));
                    }
                }
                if (ok) {
                    authed = true;
                    WireWriter w;
                    w.PutU8(kSshMsgUserauthSuccess);
                    if (!SendPacket(w.buf)) return false;
                } else {
                    WireWriter w;
                    w.PutU8(kSshMsgUserauthFailure);
                    w.PutStr(cfg_.require_auth ? "password" : "none,password");
                    w.PutU8(0);
                    if (!SendPacket(w.buf)) return false;
                }
            } else if (msg == kSshMsgChannelOpen && authed) {
                std::string ctype;
                uint32_t sender_ch = 0, init_win = 0, max_pkt = 0;
                if (!r.GetStr(ctype) || !r.GetU32(sender_ch) || !r.GetU32(init_win) || !r.GetU32(max_pkt)) {
                    return false;
                }
                if (ctype == "session" && !chan_open) {
                    chan_open = true;
                    cli_chan_id = sender_ch;
                    cli_max_pkt = std::clamp<uint32_t>(max_pkt, 4096u, 32768u);
                    rx_window = 2u * 1024u * 1024u;
                    WireWriter w;
                    w.PutU8(kSshMsgChannelOpenConfirm);
                    w.PutU32(cli_chan_id);
                    w.PutU32(0); // server channel id
                    w.PutU32(rx_window);
                    w.PutU32(32768u);
                    if (!SendPacket(w.buf)) return false;
                } else {
                    WireWriter w;
                    w.PutU8(kSshMsgChannelOpenFailure);
                    w.PutU32(sender_ch);
                    w.PutU32(2); // administratively prohibited
                    w.PutStr("Only single session channel supported");
                    w.PutStr("");
                    if (!SendPacket(w.buf)) return false;
                }
            } else if (msg == kSshMsgChannelRequest && chan_open) {
                uint32_t recip = 0;
                std::string req_type;
                uint8_t want_reply = 0;
                if (!r.GetU32(recip) || !r.GetStr(req_type) || !r.GetU8(want_reply)) return false;
                bool ok = false;
                if (req_type == "subsystem") {
                    std::string sub;
                    if (r.GetStr(sub) && sub == "sftp") {
                        sftp_ready = true;
                        ok = true;
                    }
                }
                if (want_reply) {
                    WireWriter w;
                    w.PutU8(ok ? kSshMsgChannelSuccess : kSshMsgChannelFailure);
                    w.PutU32(cli_chan_id);
                    if (!SendPacket(w.buf)) return false;
                }
            } else if (msg == kSshMsgChannelWindowAdjust) {
                // Handled gracefully
            } else if (msg == kSshMsgChannelData && sftp_ready) {
                uint32_t recip = 0;
                std::vector<uint8_t> chunk;
                if (!r.GetU32(recip) || !r.GetBlob(chunk)) return false;
                sftp_rx_buf.insert(sftp_rx_buf.end(), chunk.begin(), chunk.end());

                if (rx_window <= chunk.size()) rx_window = 0;
                else rx_window -= static_cast<uint32_t>(chunk.size());
                if (rx_window < 1024u * 1024u) {
                    const uint32_t add = 2u * 1024u * 1024u;
                    rx_window += add;
                    WireWriter wa;
                    wa.PutU8(kSshMsgChannelWindowAdjust);
                    wa.PutU32(cli_chan_id);
                    wa.PutU32(add);
                    if (!SendPacket(wa.buf)) return false;
                }

                // Process all complete SFTP packets in buffer
                while (sftp_rx_buf.size() >= 4) {
                    const uint32_t flen = (static_cast<uint32_t>(sftp_rx_buf[0]) << 24) |
                                          (static_cast<uint32_t>(sftp_rx_buf[1]) << 16) |
                                          (static_cast<uint32_t>(sftp_rx_buf[2]) << 8) |
                                          static_cast<uint32_t>(sftp_rx_buf[3]);
                    if (flen == 0 || flen > 512 * 1024) return false;
                    if (sftp_rx_buf.size() < 4 + flen) break;

                    std::vector<uint8_t> sftp_reply;
                    HandleSftpFrame(sftp_rx_buf.data() + 4, flen, sftp_reply);
                    sftp_rx_buf.erase(sftp_rx_buf.begin(), sftp_rx_buf.begin() + 4 + flen);

                    if (!sftp_reply.empty()) {
                        // Frame with 4-byte length prefix and chunk across SSH_MSG_CHANNEL_DATA
                        std::vector<uint8_t> framed(4 + sftp_reply.size());
                        const uint32_t rlen = static_cast<uint32_t>(sftp_reply.size());
                        framed[0] = static_cast<uint8_t>((rlen >> 24) & 0xFFu);
                        framed[1] = static_cast<uint8_t>((rlen >> 16) & 0xFFu);
                        framed[2] = static_cast<uint8_t>((rlen >> 8) & 0xFFu);
                        framed[3] = static_cast<uint8_t>(rlen & 0xFFu);
                        std::memcpy(framed.data() + 4, sftp_reply.data(), sftp_reply.size());

                        size_t off = 0;
                        while (off < framed.size()) {
                            const size_t piece = std::min<size_t>(framed.size() - off, cli_max_pkt);
                            WireWriter cw;
                            cw.PutU8(kSshMsgChannelData);
                            cw.PutU32(cli_chan_id);
                            cw.PutU32(static_cast<uint32_t>(piece));
                            cw.PutBytes(framed.data() + off, piece);
                            if (!SendPacket(cw.buf)) return false;
                            off += piece;
                        }
                    }
                }
            } else if (msg == kSshMsgChannelEof || msg == kSshMsgChannelClose) {
                WireWriter cw;
                cw.PutU8(kSshMsgChannelClose);
                cw.PutU32(cli_chan_id);
                SendPacket(cw.buf);
                return true;
            } else if (msg == kSshMsgKexInit) {
                // RFC 4253 §9: In-session key re-exchange (preserves original session_id_ and packet seq counters)
                if (!RunKeyExchange(&pay)) return false;
            } else if (msg == kSshMsgGlobalRequest) {
                // RFC 4254 §4: Reply SSH_MSG_REQUEST_FAILURE (82) to keepalive@... and global requests wanting a reply
                std::string req_name;
                uint8_t want_reply = 0;
                if (!r.GetStr(req_name) || !r.GetU8(want_reply)) return false;
                if (want_reply != 0) {
                    WireWriter gw;
                    gw.PutU8(kSshMsgRequestFailure);
                    if (!SendPacket(gw.buf)) return false;
                }
            } else {
                WireWriter uw;
                uw.PutU8(kSshMsgUnimplemented);
                uw.PutU32(rx_seq_ - 1);
                SendPacket(uw.buf);
            }
        }
        return true;
    }

    static void BuildStatus(std::vector<uint8_t>& out, uint32_t req_id, uint32_t code, const std::string& msg) {
        WireWriter w;
        w.PutU8(kSftpStatus);
        w.PutU32(req_id);
        w.PutU32(code);
        w.PutStr(msg);
        w.PutStr("en");
        out = std::move(w.buf);
    }

    std::string AllocHandle(SftpHandle h) {
        const uint32_t id = ++next_handle_id_;
        const std::string key = "h" + std::to_string(id);
        handles_[key] = std::move(h);
        return key;
    }

    void HandleSftpFrame(const uint8_t* frame, size_t len, std::vector<uint8_t>& out) {
        WireReader r(frame, len);
        uint8_t type = 0;
        if (!r.GetU8(type)) return;

        if (type == kSftpInit) {
            WireWriter w;
            w.PutU8(kSftpVersion);
            w.PutU32(3); // SFTP v3
            out = std::move(w.buf);
            return;
        }

        uint32_t req_id = 0;
        if (!r.GetU32(req_id)) return;

        if (type == kSftpRealpath) {
            std::string raw_utf8;
            if (!r.GetStr(raw_utf8)) { BuildStatus(out, req_id, kFxFailure, "bad realpath"); return; }
            const std::wstring norm = NormalizeSftpVPath(Utf8ToWide(raw_utf8));
            const std::string norm_u8 = WideToUtf8(norm);
            WireWriter w;
            w.PutU8(kSftpName);
            w.PutU32(req_id);
            w.PutU32(1);
            w.PutStr(norm_u8);
            w.PutStr(norm_u8);
            WriteSftpAttrs(w, true, 0, 0, false);
            out = std::move(w.buf);
            return;
        }

        if (type == kSftpStat || type == kSftpLstat) {
            std::string path_u8;
            if (!r.GetStr(path_u8)) { BuildStatus(out, req_id, kFxFailure, "bad stat"); return; }
            const std::wstring vpath = NormalizeSftpVPath(Utf8ToWide(path_u8));
            if (vpath == L"/") {
                WireWriter w;
                w.PutU8(kSftpAttrs);
                w.PutU32(req_id);
                WriteSftpAttrs(w, true, 0, 0, true);
                out = std::move(w.buf);
                return;
            }
            std::wstring local;
            ShareItem sh;
            if (!ResolveSftpPath(cfg_, vpath, local, &sh)) {
                BuildStatus(out, req_id, kFxNoSuchFile, "no such file");
                return;
            }
            bool is_dir = false;
            uint64_t sz = 0;
            uint32_t mt = 0;
            if (!StatLocalPath(local, is_dir, sz, mt)) {
                BuildStatus(out, req_id, kFxNoSuchFile, "not found");
                return;
            }
            WireWriter w;
            w.PutU8(kSftpAttrs);
            w.PutU32(req_id);
            WriteSftpAttrs(w, is_dir, sz, mt, sh.read_only);
            out = std::move(w.buf);
            return;
        }

        if (type == kSftpFstat) {
            std::string hid;
            if (!r.GetStr(hid)) { BuildStatus(out, req_id, kFxFailure, "bad fstat"); return; }
            auto it = handles_.find(hid);
            if (it == handles_.end()) { BuildStatus(out, req_id, kFxFailure, "invalid handle"); return; }
            bool is_dir = it->second.is_dir;
            uint64_t sz = 0;
            uint32_t mt = 0;
            if (!it->second.local_path.empty()) {
                StatLocalPath(it->second.local_path, is_dir, sz, mt);
            }
            WireWriter w;
            w.PutU8(kSftpAttrs);
            w.PutU32(req_id);
            WriteSftpAttrs(w, is_dir, sz, mt, it->second.read_only);
            out = std::move(w.buf);
            return;
        }

        if (type == kSftpOpendir) {
            std::string path_u8;
            if (!r.GetStr(path_u8)) { BuildStatus(out, req_id, kFxFailure, "bad opendir"); return; }
            const std::wstring vpath = NormalizeSftpVPath(Utf8ToWide(path_u8));
            SftpHandle h;
            h.is_dir = true;
            if (vpath == L"/") {
                h.read_only = true;
                for (const auto& sh : cfg_.shares) {
                    if (!sh.enabled) continue;
                    h.dir_entries.push_back({sh.alias, true, 0, 0, sh.read_only});
                }
            } else {
                std::wstring local;
                ShareItem sh;
                if (!ResolveSftpPath(cfg_, vpath, local, &sh)) {
                    BuildStatus(out, req_id, kFxNoSuchFile, "no such directory");
                    return;
                }
                const DWORD attr = GetFileAttributesW(local.c_str());
                if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    BuildStatus(out, req_id, kFxNoSuchFile, "not a directory");
                    return;
                }
                h.local_path = local;
                h.read_only = sh.read_only;
                std::wstring pattern = local;
                if (!pattern.empty() && pattern.back() != L'\\') pattern.push_back(L'\\');
                pattern.push_back(L'*');
                WIN32_FIND_DATAW fd{};
                HANDLE fh = FindFirstFileW(pattern.c_str(), &fd);
                if (fh != INVALID_HANDLE_VALUE) {
                    do {
                        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                        const bool is_d = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        const uint64_t fsz = is_d ? 0ULL : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
                        h.dir_entries.push_back({fd.cFileName, is_d, fsz, FileTimeToUnixSec(fd.ftLastWriteTime), sh.read_only});
                    } while (FindNextFileW(fh, &fd));
                    FindClose(fh);
                }
            }
            const std::string hid = AllocHandle(std::move(h));
            WireWriter w;
            w.PutU8(kSftpHandle);
            w.PutU32(req_id);
            w.PutStr(hid);
            out = std::move(w.buf);
            return;
        }

        if (type == kSftpReaddir) {
            std::string hid;
            if (!r.GetStr(hid)) { BuildStatus(out, req_id, kFxFailure, "bad readdir"); return; }
            auto it = handles_.find(hid);
            if (it == handles_.end() || !it->second.is_dir) {
                BuildStatus(out, req_id, kFxFailure, "invalid dir handle");
                return;
            }
            auto& h = it->second;
            if (h.dir_pos >= h.dir_entries.size()) {
                BuildStatus(out, req_id, kFxEof, "eof");
                return;
            }
            const size_t batch = std::min<size_t>(64, h.dir_entries.size() - h.dir_pos);
            WireWriter w;
            w.PutU8(kSftpName);
            w.PutU32(req_id);
            w.PutU32(static_cast<uint32_t>(batch));
            for (size_t i = 0; i < batch; ++i) {
                const auto& e = h.dir_entries[h.dir_pos++];
                const std::string n8 = WideToUtf8(e.name);
                const std::string longname = (e.is_dir ? "drwxr-xr-x 1 blink blink " : "-rw-r--r-- 1 blink blink ") +
                                             std::to_string(e.size_bytes) + " Jan 1 00:00 " + n8;
                w.PutStr(n8);
                w.PutStr(longname);
                WriteSftpAttrs(w, e.is_dir, e.size_bytes, e.mtime, e.read_only);
            }
            out = std::move(w.buf);
            return;
        }

        if (type == kSftpOpen) {
            std::string path_u8;
            uint32_t pflags = 0;
            if (!r.GetStr(path_u8) || !r.GetU32(pflags)) {
                BuildStatus(out, req_id, kFxFailure, "bad open");
                return;
            }
            std::wstring local;
            ShareItem sh;
            if (!ResolveSftpPath(cfg_, Utf8ToWide(path_u8), local, &sh)) {
                BuildStatus(out, req_id, kFxNoSuchFile, "no such path");
                return;
            }
            const bool want_write = (pflags & (kFxfWrite | kFxfAppend | kFxfCreat | kFxfTrunc)) != 0;
            if (want_write && sh.read_only) {
                BuildStatus(out, req_id, kFxPermissionDenied, "share is read-only");
                return;
            }
            DWORD access = 0;
            if (pflags & kFxfRead) access |= GENERIC_READ;
            if (want_write) access |= GENERIC_WRITE;
            if (access == 0) access = GENERIC_READ;

            DWORD disp = OPEN_EXISTING;
            if ((pflags & kFxfCreat) && (pflags & kFxfExcl)) disp = CREATE_NEW;
            else if ((pflags & kFxfCreat) && (pflags & kFxfTrunc)) disp = CREATE_ALWAYS;
            else if (pflags & kFxfCreat) disp = OPEN_ALWAYS;
            else if (pflags & kFxfTrunc) disp = TRUNCATE_EXISTING;

            HANDLE fh = CreateFileW(local.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (fh == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                const uint32_t code = (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
                    ? kFxNoSuchFile
                    : ((err == ERROR_ACCESS_DENIED) ? kFxPermissionDenied : kFxFailure);
                BuildStatus(out, req_id, code, "open failed");
                return;
            }
            SftpHandle h;
            h.is_dir = false;
            h.file = fh;
            h.local_path = local;
            h.read_only = sh.read_only;
            const std::string hid = AllocHandle(std::move(h));
            WireWriter w;
            w.PutU8(kSftpHandle);
            w.PutU32(req_id);
            w.PutStr(hid);
            out = std::move(w.buf);
            return;
        }

        if (type == kSftpRead) {
            std::string hid;
            uint64_t offset = 0;
            uint32_t req_len = 0;
            if (!r.GetStr(hid) || !r.GetU64(offset) || !r.GetU32(req_len)) {
                BuildStatus(out, req_id, kFxFailure, "bad read");
                return;
            }
            auto it = handles_.find(hid);
            if (it == handles_.end() || it->second.is_dir || it->second.file == INVALID_HANDLE_VALUE) {
                BuildStatus(out, req_id, kFxFailure, "invalid file handle");
                return;
            }
            const uint32_t want = std::min<uint32_t>(req_len, 65536u);
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(offset);
            if (!SetFilePointerEx(it->second.file, li, nullptr, FILE_BEGIN)) {
                BuildStatus(out, req_id, kFxFailure, "seek failed");
                return;
            }
            std::vector<uint8_t> buf(want);
            DWORD got = 0;
            if (!ReadFile(it->second.file, buf.data(), want, &got, nullptr)) {
                BuildStatus(out, req_id, kFxFailure, "read failed");
                return;
            }
            if (got == 0) {
                BuildStatus(out, req_id, kFxEof, "eof");
                return;
            }
            g_sftp_srv_read_payload_bytes.fetch_add(got, std::memory_order_relaxed);
            WireWriter w;
            w.PutU8(kSftpData);
            w.PutU32(req_id);
            w.PutU32(got);
            w.PutBytes(buf.data(), got);
            out = std::move(w.buf);
            return;
        }

        if (type == kSftpWrite) {
            std::string hid;
            uint64_t offset = 0;
            std::vector<uint8_t> data;
            if (!r.GetStr(hid) || !r.GetU64(offset) || !r.GetBlob(data)) {
                BuildStatus(out, req_id, kFxFailure, "bad write");
                return;
            }
            auto it = handles_.find(hid);
            if (it == handles_.end() || it->second.is_dir || it->second.file == INVALID_HANDLE_VALUE) {
                BuildStatus(out, req_id, kFxFailure, "invalid file handle");
                return;
            }
            if (it->second.read_only) {
                BuildStatus(out, req_id, kFxPermissionDenied, "read-only");
                return;
            }
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(offset);
            if (!SetFilePointerEx(it->second.file, li, nullptr, FILE_BEGIN)) {
                BuildStatus(out, req_id, kFxFailure, "seek failed");
                return;
            }
            DWORD written = 0;
            if (!data.empty() && !WriteFile(it->second.file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr)) {
                BuildStatus(out, req_id, kFxFailure, "write failed");
                return;
            }
            BuildStatus(out, req_id, kFxOk, "ok");
            return;
        }

        if (type == kSftpClose) {
            std::string hid;
            if (!r.GetStr(hid)) { BuildStatus(out, req_id, kFxFailure, "bad close"); return; }
            auto it = handles_.find(hid);
            if (it != handles_.end()) {
                if (it->second.file != INVALID_HANDLE_VALUE) CloseHandle(it->second.file);
                handles_.erase(it);
            }
            BuildStatus(out, req_id, kFxOk, "ok");
            return;
        }

        if (type == kSftpMkdir) {
            std::string path_u8;
            if (!r.GetStr(path_u8)) { BuildStatus(out, req_id, kFxFailure, "bad mkdir"); return; }
            std::wstring local;
            ShareItem sh;
            if (!ResolveSftpPath(cfg_, Utf8ToWide(path_u8), local, &sh)) {
                BuildStatus(out, req_id, kFxNoSuchFile, "invalid path");
                return;
            }
            if (sh.read_only) { BuildStatus(out, req_id, kFxPermissionDenied, "read-only"); return; }
            if (CreateDirectoryW(local.c_str(), nullptr)) BuildStatus(out, req_id, kFxOk, "ok");
            else BuildStatus(out, req_id, kFxFailure, "mkdir failed");
            return;
        }

        if (type == kSftpRmdir || type == kSftpRemove) {
            std::string path_u8;
            if (!r.GetStr(path_u8)) { BuildStatus(out, req_id, kFxFailure, "bad remove"); return; }
            std::wstring local;
            ShareItem sh;
            if (!ResolveSftpPath(cfg_, Utf8ToWide(path_u8), local, &sh)) {
                BuildStatus(out, req_id, kFxNoSuchFile, "not found");
                return;
            }
            if (sh.read_only) { BuildStatus(out, req_id, kFxPermissionDenied, "read-only"); return; }
            const BOOL ok = (type == kSftpRmdir) ? RemoveDirectoryW(local.c_str()) : DeleteFileW(local.c_str());
            BuildStatus(out, req_id, ok ? kFxOk : kFxFailure, ok ? "ok" : "delete failed");
            return;
        }

        if (type == kSftpRename) {
            std::string old_u8, new_u8;
            if (!r.GetStr(old_u8) || !r.GetStr(new_u8)) {
                BuildStatus(out, req_id, kFxFailure, "bad rename");
                return;
            }
            std::wstring old_local, new_local;
            ShareItem old_sh, new_sh;
            if (!ResolveSftpPath(cfg_, Utf8ToWide(old_u8), old_local, &old_sh) ||
                !ResolveSftpPath(cfg_, Utf8ToWide(new_u8), new_local, &new_sh)) {
                BuildStatus(out, req_id, kFxNoSuchFile, "invalid path");
                return;
            }
            if (old_sh.read_only || new_sh.read_only) {
                BuildStatus(out, req_id, kFxPermissionDenied, "read-only");
                return;
            }
            const BOOL ok = MoveFileExW(old_local.c_str(), new_local.c_str(), MOVEFILE_REPLACE_EXISTING);
            BuildStatus(out, req_id, ok ? kFxOk : kFxFailure, ok ? "ok" : "rename failed");
            return;
        }

        if (type == kSftpSetstat || type == kSftpFsetstat) {
            BuildStatus(out, req_id, kFxOk, "ok");
            return;
        }

        BuildStatus(out, req_id, kFxOpUnsupported, "unsupported");
    }

    SOCKET sock_ = INVALID_SOCKET;
    ShareConfig cfg_;
    HostKeyPair hk_;
    std::string cli_ver_;
    std::string srv_ver_;
    uint8_t session_id_[32]{};
    bool has_session_id_ = false;
    uint32_t tx_seq_ = 0;
    uint32_t rx_seq_ = 0;
    AesCtrCipher tx_cipher_;
    AesCtrCipher rx_cipher_;
    std::vector<uint8_t> tx_mac_key_;
    std::vector<uint8_t> rx_mac_key_;
    uint32_t next_handle_id_ = 0;
    std::unordered_map<std::string, SftpHandle> handles_;
};

// ---------------------------------------------------------------------------
// Singleton Listener Lifecycle
// ---------------------------------------------------------------------------
std::mutex g_sftp_srv_mu;
std::atomic<bool> g_sftp_srv_running{false};
std::thread g_sftp_srv_thread;
SOCKET g_sftp_srv_listen = INVALID_SOCKET;
ShareConfig g_sftp_srv_cfg;
uint16_t g_sftp_srv_port = 0;

void SftpAcceptLoop() {
    HostKeyPair hk;
    if (!LoadOrCreateHostKey(hk)) {
        g_sftp_srv_running.store(false);
        return;
    }

    while (g_sftp_srv_running.load()) {
        SOCKET ls = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(g_sftp_srv_mu);
            ls = g_sftp_srv_listen;
        }
        if (ls == INVALID_SOCKET) break;

        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{0, 250000};
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;

        SOCKET cli = accept(ls, nullptr, nullptr);
        if (cli == INVALID_SOCKET) continue;

        ShareConfig cfg_copy;
        {
            std::lock_guard<std::mutex> lock(g_sftp_srv_mu);
            cfg_copy = g_sftp_srv_cfg;
        }
        std::thread([cli, cfg_copy = std::move(cfg_copy), hk]() mutable {
            SshSftpSession sess(cli, std::move(cfg_copy), std::move(hk));
            sess.Run();
        }).detach();
    }
}

} // namespace

void StopSftpServer() {
    g_sftp_srv_running.store(false);
    {
        std::lock_guard<std::mutex> lock(g_sftp_srv_mu);
        if (g_sftp_srv_listen != INVALID_SOCKET) {
            closesocket(g_sftp_srv_listen);
            g_sftp_srv_listen = INVALID_SOCKET;
        }
        g_sftp_srv_port = 0;
    }
    if (g_sftp_srv_thread.joinable()) g_sftp_srv_thread.join();
}

bool StartOrUpdateSftpServer(const ShareConfig& cfg, std::wstring* out_err) {
    if (!cfg.enabled || !cfg.enable_sftp) {
        StopSftpServer();
        return true;
    }
    if (!EnsureNetStackInit()) {
        if (out_err) *out_err = L"Winsock 初始化失败";
        return false;
    }

    const uint16_t want_port = (cfg.sftp_port == 0) ? 2222 : cfg.sftp_port;
    {
        std::lock_guard<std::mutex> lock(g_sftp_srv_mu);
        if (g_sftp_srv_running.load() && g_sftp_srv_port == want_port) {
            g_sftp_srv_cfg = cfg;
            return true;
        }
    }

    StopSftpServer();

    HostKeyPair hk;
    if (!LoadOrCreateHostKey(hk)) {
        if (out_err) *out_err = L"初始化 SFTP 主机密钥失败";
        return false;
    }

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        if (out_err) *out_err = L"创建 SFTP 监听套接字失败";
        return false;
    }
    BOOL excl = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(want_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, SOMAXCONN) != 0) {
        closesocket(ls);
        if (out_err) *out_err = L"SFTP 端口 " + std::to_wstring(want_port) + L" 已被占用或无监听权限，请更换端口";
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_sftp_srv_mu);
        g_sftp_srv_cfg = cfg;
        g_sftp_srv_listen = ls;
        g_sftp_srv_port = want_port;
        g_sftp_srv_running.store(true);
    }
    g_sftp_srv_thread = std::thread(SftpAcceptLoop);
    return true;
}

bool IsSftpServerRunning() {
    return g_sftp_srv_running.load();
}

} // namespace blink::remote::detail

namespace blink::remote {

void ResetSftpServerReadPayloadBytes() {
    detail::g_sftp_srv_read_payload_bytes.store(0, std::memory_order_relaxed);
}

uint64_t GetSftpServerReadPayloadBytes() {
    return detail::g_sftp_srv_read_payload_bytes.load(std::memory_order_relaxed);
}

} // namespace blink::remote
