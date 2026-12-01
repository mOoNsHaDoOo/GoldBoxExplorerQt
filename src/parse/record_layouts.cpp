#include "parse/record_layouts.h"

#include <algorithm>
#include <cstring>
#include <functional>

namespace {

quint32 readBe(const QByteArray &data, int offset, int width)
{
    quint32 value = 0;
    for (int i = 0; i < width; ++i)
        value = (value << 8) | static_cast<quint8>(data.at(offset + i));
    return value;
}

qint32 signExtend(quint32 value, int width)
{
    const int bits = width * 8;
    if (bits >= 32)
        return static_cast<qint32>(value);
    const quint32 sign = 1u << (bits - 1);
    return static_cast<qint32>((value ^ sign) - sign);
}

bool isTextField(const RecordLayouts::RecordField &field)
{
    return field.width == 1 && field.count >= 8 && std::strstr(field.name, "name") != nullptr;
}

} // namespace

namespace RecordLayouts {

const RecordLayout *find(const char *id)
{
    for (int i = 0; i < layoutCount; ++i) {
        if (std::strcmp(layouts[i].id, id) == 0)
            return &layouts[i];
    }
    return nullptr;
}

QVector<FieldValue> describe(const RecordLayout &layout, const QByteArray &record)
{
    QVector<FieldValue> out;
    for (int f = 0; f < layout.fieldCount; ++f) {
        const RecordField &field = layout.fields[f];
        FieldValue v;
        v.offset = field.offset;
        v.name = QString::fromLatin1(field.name);
        v.description = QString::fromLatin1(field.description);
        const int last = field.offset + (field.count - 1) * field.step + field.width;
        if (last > record.size()) {
            v.value = QStringLiteral("(outside the data)");
            out.append(v);
            continue;
        }
        if (isTextField(field)) {
            v.value = QString::fromLatin1(record.mid(field.offset, field.count)).section(QChar(0), 0, 0);
        } else {
            QStringList values;
            const int shown = qMin(field.count, 64);
            for (int i = 0; i < shown; ++i) {
                const quint32 raw = readBe(record, field.offset + i * field.step, field.width);
                values.append(field.isSigned ? QString::number(signExtend(raw, field.width))
                                             : QString::number(raw));
            }
            if (shown < field.count)
                values.append(QStringLiteral("... (%1 elements)").arg(field.count));
            v.value = values.join(QLatin1Char(' '));
        }
        QStringList raw;
        const int rawCount = qMin(field.count, 16);
        for (int i = 0; i < rawCount; ++i)
            raw.append(QString::fromLatin1(record.mid(field.offset + i * field.step, field.width).toHex()));
        if (rawCount < field.count)
            raw.append(QStringLiteral("..."));
        v.raw = raw.join(QLatin1Char(' '));
        out.append(v);
    }
    return out;
}

} // namespace RecordLayouts

namespace DkkGlobals {

namespace {

quint32 be32(const QByteArray &d, int o)
{
    return o >= 0 && o + 4 <= d.size() ? readBe(d, o, 4) : 0;
}

} // namespace

bool looksLikeGlobals(const QByteArray &file)
{
    if (file.size() < 0x20 || be32(file, 0) != static_cast<quint32>(imageSize))
        return false;
    const quint32 tree = be32(file, 4);
    const quint32 words = be32(file, 8);
    return tree > 0x0C && words > tree && words < static_cast<quint32>(file.size());
}

// H032: Huffman walk (inner node: word = jump for bit 1; leaf: 0 then a
// negative literal byte or a word-table offset), then run-length pairs
// (n, v) = n words v:v, (0, n) = 2n literal bytes.
QByteArray unpack(const QByteArray &file, QString *error)
{
    if (!looksLikeGlobals(file)) {
        if (error)
            *error = QStringLiteral("Not a globals.daa image.");
        return {};
    }
    const int tree = static_cast<int>(be32(file, 4));
    const int words = static_cast<int>(be32(file, 8));
    int bits = 0x0C;
    quint32 current = be32(file, bits);
    bits += 4;
    int bit = 31;
    QByteArray out;
    out.reserve(imageSize + 0x100);
    bool ok = true;

    auto decode = [&](int count) {
        while (count > 0 && ok) {
            int node = tree;
            for (int guard = 0;; ++guard) {
                if (node + 2 > file.size() || guard > 64) {
                    ok = false;
                    return;
                }
                const qint16 w = static_cast<qint16>(readBe(file, node, 2));
                node += 2;
                if (w == 0)
                    break;
                if ((current >> bit) & 1u)
                    node += w;
                if (--bit < 0) {
                    bit = 31;
                    if (bits + 4 > file.size()) {
                        ok = false;
                        return;
                    }
                    current = be32(file, bits);
                    bits += 4;
                }
            }
            if (node + 2 > file.size()) {
                ok = false;
                return;
            }
            const qint16 v = static_cast<qint16>(readBe(file, node, 2));
            if (v < 0) {
                out.append(static_cast<char>(v & 0xFF));
                count -= 1;
            } else {
                if (words + v + 2 > file.size()) {
                    ok = false;
                    return;
                }
                out.append(file.at(words + v));
                out.append(file.at(words + v + 1));
                count -= 2;
            }
        }
    };

    int left = imageSize;
    while (left > 0 && ok) {
        decode(2);
        if (!ok || out.size() < 2)
            break;
        const quint8 n = static_cast<quint8>(out.at(out.size() - 2));
        const char v = out.at(out.size() - 1);
        out.chop(2);
        if (n != 0) {
            left -= 2 * n;
            if (left < 0)
                break;
            out.append(QByteArray(2 * n, v));
        } else {
            const int count = 2 * static_cast<quint8>(v);
            left -= count;
            if (left < 0)
                break;
            decode(count);
        }
    }
    if (!ok || out.size() < imageSize) {
        if (error)
            *error = QStringLiteral("globals.daa stream ends after %1 of %2 bytes.").arg(out.size()).arg(imageSize);
        return {};
    }
    out.truncate(imageSize);
    return out;
}

QByteArray pack(const QByteArray &image)
{
    if (image.size() != imageSize)
        return {};
    // 1. run-length pairs over words: (n, v) = n words v:v, (0, n) + 2n bytes
    QByteArray tokens;
    const int words = imageSize / 2;
    auto word = [&image](int i) { return image.mid(2 * i, 2); };
    QByteArray literal;
    auto flush = [&]() {
        while (!literal.isEmpty()) {
            const int n = qMin(255, int(literal.size()) / 2);
            tokens.append(char(0));
            tokens.append(char(n));
            tokens.append(literal.left(2 * n));
            literal.remove(0, 2 * n);
        }
    };
    int i = 0;
    while (i < words) {
        const QByteArray w = word(i);
        int run = 1;
        if (w.at(0) == w.at(1)) {
            while (i + run < words && run < 255 && word(i + run) == w)
                ++run;
        }
        if (run >= 2) {
            flush();
            tokens.append(char(run));
            tokens.append(w.at(0));
        } else {
            literal.append(w);
        }
        i += run;
    }
    flush();

    // 2. Huffman code over the token bytes
    struct Node
    {
        qint64 weight = 0;
        int symbol = -1;
        int zero = -1;
        int one = -1;
    };
    QVector<Node> nodes;
    QVector<qint64> count(256, 0);
    for (char c : tokens)
        ++count[quint8(c)];
    QVector<int> live;
    for (int b = 0; b < 256; ++b) {
        if (count[b]) {
            Node n;
            n.weight = count[b];
            n.symbol = b;
            live.append(nodes.size());
            nodes.append(n);
        }
    }
    if (live.isEmpty())
        return {};
    while (live.size() > 1) {
        std::sort(live.begin(), live.end(), [&nodes](int a, int b) {
            return nodes[a].weight != nodes[b].weight ? nodes[a].weight > nodes[b].weight : a > b;
        });
        const int a = live.takeLast();
        const int b = live.takeLast();
        Node n;
        n.weight = nodes[a].weight + nodes[b].weight;
        n.zero = a;
        n.one = b;
        live.append(nodes.size());
        nodes.append(n);
    }
    const int root = live.first();
    QVector<QVector<quint8>> code(256);
    std::function<void(int, QVector<quint8>)> walk = [&](int n, QVector<quint8> path) {
        if (nodes[n].symbol >= 0) {
            code[nodes[n].symbol] = path;
            return;
        }
        QVector<quint8> zero = path;
        zero.append(0);
        walk(nodes[n].zero, zero);
        path.append(1);
        walk(nodes[n].one, path);
    };
    walk(root, {});

    // tree: inner node = word w (bit 1: skip w bytes after it), leaf = 0, value
    QByteArray tree;
    auto put16 = [](QByteArray &d, int at, int v) {
        d[at] = char((v >> 8) & 0xFF);
        d[at + 1] = char(v & 0xFF);
    };
    std::function<void(int)> emitNode = [&](int n) {
        const int at = tree.size();
        tree.append(2, '\0');
        if (nodes[n].symbol >= 0) {
            put16(tree, at, 0);
            tree.append(2, '\0');
            put16(tree, at + 2, 0xFF00 | nodes[n].symbol);
            return;
        }
        emitNode(nodes[n].zero);
        put16(tree, at, tree.size() - (at + 2));
        emitNode(nodes[n].one);
    };
    emitNode(root);

    QByteArray bitsOut;
    quint32 current = 0;
    int filled = 0;
    for (char c : tokens) {
        for (quint8 b : code[quint8(c)]) {
            current = (current << 1) | b;
            if (++filled == 32) {
                for (int k = 3; k >= 0; --k)
                    bitsOut.append(char((current >> (8 * k)) & 0xFF));
                current = 0;
                filled = 0;
            }
        }
    }
    if (filled) {
        current <<= (32 - filled);
        for (int k = 3; k >= 0; --k)
            bitsOut.append(char((current >> (8 * k)) & 0xFF));
    }
    if (bitsOut.isEmpty())
        bitsOut.append(4, '\0');

    QByteArray out;
    auto put32 = [&out](quint32 v) {
        for (int k = 3; k >= 0; --k)
            out.append(char((v >> (8 * k)) & 0xFF));
    };
    const quint32 treeAt = 0x0C + quint32(bitsOut.size());
    put32(quint32(imageSize));
    put32(treeAt);
    put32(treeAt + quint32(tree.size()));
    out += bitsOut;
    out += tree;
    out.append(2, '\0');      // word table (unused)
    out.append(2, '\0');
    return unpack(out) == image ? out : QByteArray();
}

} // namespace DkkGlobals
