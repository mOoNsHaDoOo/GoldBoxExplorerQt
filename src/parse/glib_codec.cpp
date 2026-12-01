#include "parse/glib_codec.h"

#include <QHash>
#include <QVector>

#include <algorithm>

namespace {

constexpr int kHeaderSize = 16;
constexpr int kSlice = 0x2000;

quint32 be32(const QByteArray &data, int offset)
{
    if (offset < 0 || offset + 4 > data.size())
        return 0;
    return (static_cast<quint32>(static_cast<quint8>(data.at(offset))) << 24)
           | (static_cast<quint32>(static_cast<quint8>(data.at(offset + 1))) << 16)
           | (static_cast<quint32>(static_cast<quint8>(data.at(offset + 2))) << 8)
           | static_cast<quint32>(static_cast<quint8>(data.at(offset + 3)));
}

// Bounds-checked input stream; any read past the end marks it as broken.
class Input
{
public:
    Input(const QByteArray &data, int pos) : m_data(data), m_pos(pos) {}
    quint8 next()
    {
        if (m_pos >= m_data.size()) {
            m_ok = false;
            return 0;
        }
        return static_cast<quint8>(m_data.at(m_pos++));
    }
    bool ok() const { return m_ok; }

private:
    const QByteArray &m_data;
    int m_pos;
    bool m_ok = true;
};

// Output written at an explicit position: each slice starts at a fixed
// offset, whatever the previous slice produced beyond it.
class Output
{
public:
    explicit Output(int capacity) { m_data.reserve(capacity + kSlice); }
    void startAt(int pos) { m_data.truncate(pos); }
    int size() const { return m_data.size(); }
    void put(quint8 value) { m_data.append(static_cast<char>(value)); }
    bool copyBack(int distance, int count)
    {
        int from = m_data.size() - distance;
        if (from < 0)
            return false;
        for (int i = 0; i < count; ++i)
            m_data.append(m_data.at(from + i));
        return true;
    }
    QByteArray &data() { return m_data; }

private:
    QByteArray m_data;
};

// Method 5 ($454f2): decodes until the end token, returns false on damage.
bool decodeLz(Input &in, Output &out)
{
    for (int guard = 0; guard < 0x100000; ++guard) {
        const quint8 c = in.next();
        if (!in.ok())
            return false;
        if (!(c & 0x80)) {
            const quint8 b = in.next();
            for (int i = 0; i < ((b >> 3) & 3); ++i)
                out.put(in.next());
            const int distance = (((b << 2) & 0x380) | c) + 1;
            if (!out.copyBack(distance, (b & 7) + 3))
                return false;
        } else if (!(c & 0x40)) {
            const quint8 b = in.next();
            const quint8 d = in.next();
            for (int i = 0; i < (d & 3); ++i)
                out.put(in.next());
            const int distance = (((b & 0xE0) << 1) | (c & 0x3F) | ((d << 7) & 0x7E00)) + 1;
            if (!out.copyBack(distance, (b & 0x1F) + 3))
                return false;
        } else if (!(c & 0x20)) {
            int count = c & 0x0F;
            if (!(c & 0x10))
                count = (count + 1) * 4;
            for (int i = 0; i < count; ++i)
                out.put(in.next());
        } else {
            return in.ok();
        }
        if (!in.ok())
            return false;
    }
    return false;
}

// Method 3: 10-bit LZW.  flag[] is the game's state byte per code: 0 free,
// 0xFF leaf, 1 used as a prefix.  Codes 0..255 are the literal bytes.
class Lzw
{
public:
    Lzw()
        : m_flag(0x402, 0), m_suffix(0x400, 0), m_prefix(0x400, 0)
    {
        for (int i = 0; i < 0x100; ++i) {
            m_flag[i] = 0xFF;
            m_suffix[i] = static_cast<quint8>(i);
            m_prefix[i] = 0xFFFF;
        }
    }

    bool slice(Input &in, Output &out, int end)
    {
        const quint8 hi = in.next();
        const quint8 lo = in.next();
        quint16 bits = static_cast<quint16>((hi << 8) | lo);
        int previous = bits >> 6;
        int remaining = 6;
        if (!emitCode(previous, out))
            return false;
        int next = m_next;
        while (out.size() < end) {
            if (remaining) {
                bits = static_cast<quint16>((bits << 8) | in.next());
                remaining -= 2;
            } else {
                const quint8 a = in.next();
                const quint8 b = in.next();
                bits = static_cast<quint16>((a << 8) | b);
                remaining = 6;
            }
            if (!in.ok())
                return false;
            const int code = (bits >> remaining) & 0x3FF;
            int first = 0;
            if (!emitCode(code, out, &first))
                return false;
            if (next >= 0x400)
                next = recycle(previous, next);
            m_flag[previous] = 1;
            m_flag[next] = 0xFF;
            m_suffix[next] = static_cast<quint8>(first);
            m_prefix[next] = static_cast<quint16>(previous);
            ++next;
            while (next < 0x400 && m_flag[next])
                ++next;
            previous = code;
        }
        m_next = next;
        return true;
    }

private:
    bool emitCode(int code, Output &out, int *first = nullptr)
    {
        QVector<quint8> stack;
        int guard = 0;
        while (code >= 0x100) {
            if (++guard > 0x400)
                return false;
            stack.append(m_suffix[code]);
            code = m_prefix[code];
            if (code >= 0x400)
                return false;
        }
        out.put(static_cast<quint8>(code));
        for (int i = stack.size() - 1; i >= 0; --i)
            out.put(stack.at(i));
        if (first)
            *first = code;
        return true;
    }

    // $41abe: frees the leaves (except the last code) until at least $55
    // codes are free; returns the lowest free code.
    int recycle(int previous, int next)
    {
        int freed = 0;
        for (int pass = 0; pass < 64; ++pass) {
            for (int i = 0x100; i < 0x400; ++i) {
                const quint8 f = m_flag[i];
                if (f == 0xFF && i != previous) {
                    m_flag[i] = 0;
                    ++freed;
                    if (i < next)
                        next = i;
                } else if (f > 0 && f < 0x80) {
                    m_flag[i] = 0xFF;
                }
            }
            for (int i = 0x100; i < 0x400; ++i) {
                if (m_flag[i] && m_prefix[i] < 0x400)
                    m_flag[m_prefix[i]] = 1;
            }
            if (freed >= 0x55)
                break;
        }
        return next;
    }

    QVector<quint8> m_flag;
    QVector<quint8> m_suffix;
    QVector<quint16> m_prefix;
    int m_next = 0x100;
};


// ---------------------------------------------------------------------------
// Encoders.

// Method 5: greedy LZ over one slice [pos, end) of data; back references
// may reach into the previous slices (the decoder keeps them).
void encodeLzSlice(const QByteArray &data, int pos, int end, QByteArray &out)
{
    const auto *d = reinterpret_cast<const quint8 *>(data.constData());
    // hash of 3 bytes -> positions, newest last (limited search)
    QHash<quint32, QVector<int>> chains;
    auto key = [d](int i) { return (quint32(d[i]) << 16) | (quint32(d[i + 1]) << 8) | d[i + 2]; };
    auto insert = [&](int i) {
        if (i + 2 < data.size()) {
            QVector<int> &v = chains[key(i)];
            v.append(i);
            if (v.size() > 64)
                v.remove(0, v.size() - 64);
        }
    };
    const int windowStart = qMax(0, pos - 0x8000);
    for (int i = windowStart; i < pos; ++i)
        insert(i);

    QByteArray literals;
    // literal runs: 110 1nnnn (0..15 bytes) or 110 0nnnn ((n + 1) * 4 bytes);
    // 'keep' (0..3) bytes are left to go with the next reference
    auto flushLiterals = [&](int keep) {
        while (literals.size() > keep) {
            const int n = int(literals.size()) - keep;
            int take;
            if (n >= 16) {
                take = qMin(64, n / 4 * 4);
                out.append(char(0xC0 | (take / 4 - 1)));
            } else {
                take = n;
                out.append(char(0xD0 | take));
            }
            out.append(literals.left(take));
            literals.remove(0, take);
        }
    };

    int i = pos;
    while (i < end) {
        int bestLen = 0;
        int bestDist = 0;
        if (i + 2 < end) {
            const auto it = chains.constFind(key(i));
            if (it != chains.constEnd()) {
                const QVector<int> &v = it.value();
                for (int k = v.size() - 1; k >= 0; --k) {
                    const int from = v.at(k);
                    const int dist = i - from;
                    if (dist > 0x8000)
                        break;
                    int len = 0;
                    const int maxLen = qMin(34, end - i);
                    while (len < maxLen && d[from + len] == d[i + len])
                        ++len;
                    if (len > bestLen) {
                        bestLen = len;
                        bestDist = dist;
                        if (len == maxLen)
                            break;
                    }
                }
            }
        }
        if (bestLen >= 3) {
            const bool shortForm = bestDist <= 0x400 && bestLen <= 10;
            flushLiterals(3);
            const int lit = literals.size();
            const int dm = bestDist - 1;
            if (shortForm) {
                out.append(char(dm & 0x7F));
                out.append(char(((dm >> 7) << 5) | (lit << 3) | (bestLen - 3)));
            } else {
                const int len = qMin(bestLen, 34);
                out.append(char(0x80 | (dm & 0x3F)));
                out.append(char((((dm >> 6) & 7) << 5) | (len - 3)));
                out.append(char(((dm >> 9) << 2) | lit));
                bestLen = len;
            }
            out.append(literals);
            literals.clear();
            for (int k = 0; k < bestLen; ++k)
                insert(i + k);
            i += bestLen;
        } else {
            literals.append(char(d[i]));
            insert(i);
            ++i;
        }
    }
    flushLiterals(0);
    out.append(char(0xE0));
}

// Method 3: LZW with the decoder's own dictionary (codes are added one step
// late, so a code is never used before the decoder knows it).
class LzwEncoder
{
public:
    LzwEncoder()
        : m_flag(0x402, 0), m_suffix(0x400, 0), m_prefix(0x400, 0)
    {
        for (int i = 0; i < 0x100; ++i) {
            m_flag[i] = 0xFF;
            m_suffix[i] = static_cast<quint8>(i);
            m_prefix[i] = 0xFFFF;
        }
    }

    void slice(const QByteArray &data, int pos, int end, QByteArray &out)
    {
        const auto *d = reinterpret_cast<const quint8 *>(data.constData());
        quint64 acc = 0;
        int bits = 0;
        auto put = [&](int code) {
            acc = (acc << 10) | quint64(code);
            bits += 10;
            while (bits >= 8) {
                out.append(char((acc >> (bits - 8)) & 0xFF));
                bits -= 8;
            }
        };
        rebuild();
        int i = pos;
        int previous = match(d, i, end);
        put(previous);
        i += m_matchLength;
        int next = m_next;
        while (i < end) {
            const int code = match(d, i, end);
            put(code);
            i += m_matchLength;
            int first = code;
            while (first >= 0x100)
                first = m_prefix[first];
            if (next >= 0x400) {
                next = recycle(previous, next);
                rebuild();
            }
            m_flag[previous] = 1;
            if (m_flag[next] == 0)
                m_children.insert(childKey(previous, quint8(first)), next);
            m_flag[next] = 0xFF;
            m_suffix[next] = static_cast<quint8>(first);
            m_prefix[next] = static_cast<quint16>(previous);
            ++next;
            while (next < 0x400 && m_flag[next])
                ++next;
            previous = code;
        }
        m_next = next;
        if (bits > 0)
            out.append(char((acc << (8 - bits)) & 0xFF));
    }

private:
    static quint32 childKey(int prefix, quint8 suffix) { return (quint32(prefix) << 8) | suffix; }

    void rebuild()
    {
        m_children.clear();
        for (int c = 0x100; c < 0x400; ++c)
            if (m_flag[c] && m_prefix[c] < 0x400)
                m_children.insert(childKey(m_prefix[c], m_suffix[c]), c);
    }

    int match(const quint8 *d, int i, int end)
    {
        int code = d[i];
        int len = 1;
        while (i + len < end) {
            const auto it = m_children.constFind(childKey(code, d[i + len]));
            if (it == m_children.constEnd())
                break;
            code = it.value();
            ++len;
        }
        m_matchLength = len;
        return code;
    }

    // same as Lzw::recycle
    int recycle(int previous, int next)
    {
        int freed = 0;
        for (int pass = 0; pass < 64; ++pass) {
            for (int i = 0x100; i < 0x400; ++i) {
                const quint8 f = m_flag[i];
                if (f == 0xFF && i != previous) {
                    m_flag[i] = 0;
                    ++freed;
                    if (i < next)
                        next = i;
                } else if (f > 0 && f < 0x80) {
                    m_flag[i] = 0xFF;
                }
            }
            for (int i = 0x100; i < 0x400; ++i) {
                if (m_flag[i] && m_prefix[i] < 0x400)
                    m_flag[m_prefix[i]] = 1;
            }
            if (freed >= 0x55)
                break;
        }
        return next;
    }

    QVector<quint8> m_flag;
    QVector<quint8> m_suffix;
    QVector<quint16> m_prefix;
    QHash<quint32, int> m_children;
    int m_next = 0x100;
    int m_matchLength = 1;
};

} // namespace

namespace GlibCodec {

int compressionMethod(const QByteArray &library)
{
    if (library.size() < kHeaderSize || library.left(4) != QByteArrayLiteral("GLIB"))
        return -1;
    return static_cast<quint8>(library.at(10));
}

QByteArray decompress(const QByteArray &library, QString *error)
{
    const int method = compressionMethod(library);
    if (method <= 0)
        return library;

    const quint32 size = be32(library, 4);
    if (size < kHeaderSize + 2 || size > 0x1000000) {
        if (error)
            *error = QStringLiteral("GLIB library has an invalid size (%1).").arg(size);
        return {};
    }
    if (method != 3 && method != 5) {
        if (error)
            *error = QStringLiteral("GLIB compression method %1 is not supported.").arg(method);
        return {};
    }

    const int total = static_cast<int>(size) - kHeaderSize;
    Input in(library, kHeaderSize + 2);
    Output out(total);
    Lzw lzw;
    for (int pos = 0; pos < total; pos += kSlice) {
        const int end = qMin(total, pos + kSlice);
        out.startAt(pos);
        const bool ok = method == 5 ? decodeLz(in, out) : lzw.slice(in, out, end);
        if (!ok || out.size() < end) {
            if (error)
                *error = QStringLiteral("GLIB method %1 stream is damaged at output byte %2.")
                             .arg(method)
                             .arg(out.size());
            return {};
        }
    }
    out.data().truncate(total);

    QByteArray result = library.left(kHeaderSize);
    result[10] = 0;
    result.append(out.data());
    return result;
}

QByteArray compress(const QByteArray &library, int method, quint16 slack, QString *error)
{
    if (method == 0)
        return library;
    if (library.size() < kHeaderSize || library.left(4) != QByteArrayLiteral("GLIB")
        || static_cast<quint8>(library.at(10)) != 0) {
        if (error)
            *error = QStringLiteral("Not an uncompressed GLIB library.");
        return {};
    }
    if (method != 3 && method != 5) {
        if (error)
            *error = QStringLiteral("GLIB compression method %1 is not supported.").arg(method);
        return {};
    }
    const QByteArray body = library.mid(kHeaderSize);
    QByteArray stream;
    LzwEncoder lzw;
    for (int pos = 0; pos < body.size(); pos += kSlice) {
        const int end = qMin(int(body.size()), pos + kSlice);
        if (method == 5)
            encodeLzSlice(body, pos, end, stream);
        else
            lzw.slice(body, pos, end, stream);
    }
    QByteArray result = library.left(kHeaderSize);
    result[10] = static_cast<char>(method);
    const quint32 size = static_cast<quint32>(library.size());
    result[4] = static_cast<char>(size >> 24);
    result[5] = static_cast<char>(size >> 16);
    result[6] = static_cast<char>(size >> 8);
    result[7] = static_cast<char>(size);
    result.append(static_cast<char>(slack >> 8));
    result.append(static_cast<char>(slack & 0xFF));
    result.append(stream);
    if (result.size() % 2)
        result.append('\0');
    // check: the decoder must give the library back
    QString why;
    if (decompress(result, &why) != QByteArray(library).replace(10, 1, QByteArray(1, '\0'))) {
        if (error)
            *error = QStringLiteral("GLIB method %1 encoder self-check failed. %2").arg(method).arg(why);
        return {};
    }
    return result;
}

} // namespace GlibCodec
