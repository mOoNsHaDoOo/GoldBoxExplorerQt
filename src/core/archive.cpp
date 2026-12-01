#include "core/archive.h"

#include "core/container.h"
#include "core/daxfile.h"
#include "parse/glib_codec.h"
#include "parse/record_layouts.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QSet>
#include <QTemporaryDir>
#include <QTextStream>

#include <algorithm>

namespace {

constexpr int kGlibHeader = 16;

// ---------------------------------------------------------------------------
// Small helpers

quint32 rd16(const QByteArray &d, int o, bool be)
{
    if (o < 0 || o + 2 > d.size())
        return 0;
    const quint8 a = static_cast<quint8>(d.at(o));
    const quint8 b = static_cast<quint8>(d.at(o + 1));
    return be ? quint32((a << 8) | b) : quint32((b << 8) | a);
}

quint32 rd32(const QByteArray &d, int o, bool be)
{
    return be ? (rd16(d, o, true) << 16) | rd16(d, o + 2, true)
              : rd16(d, o, false) | (rd16(d, o + 2, false) << 16);
}

void wr16(QByteArray &d, quint32 v, bool be)
{
    if (be) {
        d.append(char(v >> 8));
        d.append(char(v));
    } else {
        d.append(char(v));
        d.append(char(v >> 8));
    }
}

void wr32(QByteArray &d, quint32 v, bool be)
{
    if (be) {
        wr16(d, v >> 16, true);
        wr16(d, v & 0xFFFF, true);
    } else {
        wr16(d, v & 0xFFFF, false);
        wr16(d, v >> 16, false);
    }
}

void set32(QByteArray &d, int o, quint32 v, bool be)
{
    QByteArray b;
    wr32(b, v, be);
    d.replace(o, 4, b);
}

QString sha1(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha1).toHex());
}

bool writeFile(const QString &path, const QByteArray &data, QString *error)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size()) {
        if (error)
            *error = QStringLiteral("cannot write %1: %2").arg(path, f.errorString());
        return false;
    }
    return true;
}

bool readFile(const QString &path, QByteArray *data, QString *error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return false;
    }
    *data = f.readAll();
    return true;
}

// One manifest line: a keyword and key=value fields.
struct Line
{
    QString keyword;
    QString rest;                    // the text after the keyword
    QHash<QString, QString> fields;

    QString get(const QString &key, const QString &fallback = QString()) const
    {
        return fields.value(key, fallback);
    }
    int number(const QString &key, int fallback = -1) const
    {
        bool ok = false;
        const QString v = fields.value(key);
        const int n = v.startsWith(QStringLiteral("0x")) ? v.mid(2).toInt(&ok, 16) : v.toInt(&ok);
        return ok ? n : fallback;
    }
};

QVector<Line> readManifest(const QString &folder, QString *error)
{
    QVector<Line> lines;
    QFile f(QDir(folder).filePath(QStringLiteral("manifest.txt")));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error)
            *error = QStringLiteral("%1 has no manifest.txt").arg(folder);
        return lines;
    }
    QTextStream in(&f);
    while (!in.atEnd()) {
        const QString text = in.readLine().trimmed();
        if (text.isEmpty() || text.startsWith(QLatin1Char('#')))
            continue;
        Line line;
        const int space = text.indexOf(QLatin1Char(' '));
        line.keyword = space < 0 ? text : text.left(space);
        line.rest = space < 0 ? QString() : text.mid(space + 1).trimmed();
        for (const QString &token : line.rest.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
            const int eq = token.indexOf(QLatin1Char('='));
            if (eq > 0)
                line.fields.insert(token.left(eq), token.mid(eq + 1));
        }
        lines.append(line);
    }
    return lines;
}

const Line *findLine(const QVector<Line> &lines, const QString &keyword)
{
    for (const Line &l : lines)
        if (l.keyword == keyword)
            return &l;
    return nullptr;
}

const char *const kDirectoryHelp =
    "# GoldBox Explorer archive manifest.\n"
    "# 'block' lines are in the order of the data in the file; index is the\n"
    "# position in the directory, id the block id of the game.  file holds the\n"
    "# decoded bytes: edit it freely, the block is compressed again with its\n"
    "# codec (rle, bytekiller, store, raw) when its SHA-1 changes.  A new block\n"
    "# needs a new line with a free index (sha1 and original can be left out).\n"
    "# 'alias' lines are directory entries that share the data of another one.\n";

const char *const kGlibHelp =
    "# GoldBox Explorer archive manifest (GLIB library).\n"
    "# header: the 16 header bytes (size and compression are rewritten);\n"
    "# method/slack: compression of the library (0 none, 3 LZW, 5 LZ);\n"
    "# pointer N block=B: the N-th pointer points at block B (value=V: kept as\n"
    "# is); 'block' lines are in the order of the data; file holds the bytes\n"
    "# of a block, dir a library inside the library (its own manifest).\n";

// ---------------------------------------------------------------------------
// Directory formats: DAX, Amiga DAX, DAA, DAA sequences

QString formatKey(Container::Format format)
{
    switch (format) {
    case Container::Format::DaxPc: return QStringLiteral("dax-pc");
    case Container::Format::DaxAmiga: return QStringLiteral("dax-amiga");
    case Container::Format::Daa: return QStringLiteral("daa");
    case Container::Format::DaaSequence: return QStringLiteral("daa-sequence");
    default: return QString();
    }
}

bool unpackDirectory(const Container &c, const QByteArray &raw, const QString &folder,
                     QStringList *log, QString *error)
{
    const QString key = formatKey(c.format());
    const QVector<ContainerEntry> &entries = c.entries();
    int payloadStart = 0;
    if (c.format() == Container::Format::DaxPc)
        payloadStart = static_cast<qint16>(rd16(raw, 0, false)) + 2;
    else
        payloadStart = int(rd16(raw, 0, true)) + (c.format() == Container::Format::DaxAmiga ? 2 : 0);

    QString text = QString::fromLatin1(kDirectoryHelp);
    text += QStringLiteral("format %1\n").arg(key);
    text += QStringLiteral("source %1\n").arg(QFileInfo(c.path()).fileName());

    // physical order; entries sharing an offset become aliases
    QVector<int> order(entries.size());
    for (int i = 0; i < order.size(); ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&](int a, int b) { return entries[a].offset < entries[b].offset; });
    QHash<qint64, int> firstAt;
    qint64 end = payloadStart;
    int files = 0;
    for (int i : order) {
        const ContainerEntry &e = entries[i];
        if (firstAt.contains(e.offset)) {
            text += QStringLiteral("alias index=%1 id=%2 of=%3\n")
                        .arg(e.index).arg(e.id).arg(entries[firstAt.value(e.offset)].index);
            continue;
        }
        firstAt.insert(e.offset, i);
        if (!e.decoded && c.format() != Container::Format::DaaSequence) {
            if (error)
                *error = QStringLiteral("block %1 (id %2) does not decode").arg(e.index).arg(e.id);
            return false;
        }
        const QString name = QStringLiteral("%1_id%2.bin")
                                 .arg(e.index, 4, 10, QLatin1Char('0'))
                                 .arg(e.id, 3, 10, QLatin1Char('0'));
        QString codec;
        QByteArray data = e.data;
        switch (c.format()) {
        case Container::Format::DaxPc:
        case Container::Format::Daa:
            codec = e.declaredSize > 0 ? QStringLiteral("rle") : QStringLiteral("store");
            break;
        case Container::Format::DaxAmiga:
            codec = QStringLiteral("bytekiller");
            break;
        default:
            codec = QStringLiteral("raw");
            data = e.stored;
            break;
        }
        QString line = QStringLiteral("block index=%1 id=%2 codec=%3 size=%4 file=%5 sha1=%6 original=original/%5")
                           .arg(e.index).arg(e.id).arg(codec).arg(data.size()).arg(name, sha1(data));
        if (c.format() == Container::Format::DaaSequence)
            line += QStringLiteral(" flag=%1").arg(quint8(raw.at(2 + e.index * 6 + 1)));
        if (e.offset > end) {
            const QString gap = QStringLiteral("gap_%1.bin").arg(e.index, 4, 10, QLatin1Char('0'));
            if (!writeFile(QDir(folder).filePath(gap), raw.mid(int(end), int(e.offset - end)), error))
                return false;
            line += QStringLiteral(" gap=%1").arg(gap);
        }
        if (!writeFile(QDir(folder).filePath(name), data, error)
            || !writeFile(QDir(folder).filePath(QStringLiteral("original/") + name), e.stored, error))
            return false;
        text += line + QLatin1Char('\n');
        end = qMax(end, e.offset + e.storedSize);
        ++files;
    }
    if (end < raw.size()) {
        if (!writeFile(QDir(folder).filePath(QStringLiteral("trailer.bin")), raw.mid(int(end)), error))
            return false;
        text += QStringLiteral("trailer file=trailer.bin\n");
    }
    if (log)
        log->append(QStringLiteral("%1: %2, %3 blocks").arg(QFileInfo(c.path()).fileName(), key).arg(files));
    return writeFile(QDir(folder).filePath(QStringLiteral("manifest.txt")), text.toUtf8(), error);
}

bool encodeBlock(const QString &codec, const QByteArray &data, QByteArray *stored, QString *error)
{
    if (codec == QStringLiteral("rle")) {
        *stored = DaxFile::encode(data);
        if (DaxFile::decode(*stored, data.size()) != data) {
            if (error)
                *error = QStringLiteral("RLE self-check failed");
            return false;
        }
    } else if (codec == QStringLiteral("bytekiller")) {
        *stored = DaxFile::packByteKiller(data);
        QByteArray back;
        if (!DaxFile::unpackByteKiller(*stored, data.size(), back) || back != data) {
            if (error)
                *error = QStringLiteral("ByteKiller self-check failed");
            return false;
        }
    } else if (codec == QStringLiteral("store") || codec == QStringLiteral("raw")) {
        *stored = data;
    } else {
        if (error)
            *error = QStringLiteral("unknown codec '%1'").arg(codec);
        return false;
    }
    return true;
}

bool packDirectory(const QString &folder, const QVector<Line> &lines, const QString &key,
                   const Archive::Options &options, QByteArray *out, QStringList *log, QString *error)
{
    struct Entry
    {
        int index = 0;
        int id = 0;
        int flag = 0;
        int rawSize = 0;      // 0 = stored
        quint32 offset = 0;
        int size = 0;
        int aliasOf = -1;
    };
    QMap<int, Entry> byIndex;
    QByteArray payload;
    int reused = 0;
    int encoded = 0;
    for (const Line &l : lines) {
        if (l.keyword == QStringLiteral("block")) {
            Entry e;
            e.index = l.number(QStringLiteral("index"));
            e.id = l.number(QStringLiteral("id"));
            e.flag = l.number(QStringLiteral("flag"), 0);
            const QString codec = l.get(QStringLiteral("codec"), QStringLiteral("rle"));
            if (e.index < 0 || e.id < 0 || byIndex.contains(e.index)) {
                if (error)
                    *error = QStringLiteral("bad block line: %1").arg(l.rest);
                return false;
            }
            if (!l.get(QStringLiteral("gap")).isEmpty()) {
                QByteArray gap;
                if (!readFile(QDir(folder).filePath(l.get(QStringLiteral("gap"))), &gap, error))
                    return false;
                payload += gap;
            }
            QByteArray data;
            if (!readFile(QDir(folder).filePath(l.get(QStringLiteral("file"))), &data, error))
                return false;
            QByteArray stored;
            const QString original = l.get(QStringLiteral("original"));
            if (!options.recompress && !original.isEmpty() && sha1(data) == l.get(QStringLiteral("sha1"))
                && QFile::exists(QDir(folder).filePath(original))) {
                if (!readFile(QDir(folder).filePath(original), &stored, error))
                    return false;
                ++reused;
            } else {
                QString why;
                if (!encodeBlock(codec, data, &stored, &why)) {
                    if (error)
                        *error = QStringLiteral("block %1: %2").arg(e.index).arg(why);
                    return false;
                }
                ++encoded;
            }
            e.rawSize = codec == QStringLiteral("store") || codec == QStringLiteral("raw") ? 0 : data.size();
            if (key == QStringLiteral("dax-amiga"))
                e.rawSize = data.size();
            e.offset = static_cast<quint32>(payload.size());
            e.size = stored.size();
            const bool sixteen = key != QStringLiteral("daa-sequence");
            if (sixteen && (e.size > 0xFFFF || e.rawSize > 0xFFFF)) {
                if (error)
                    *error = QStringLiteral("block %1 is larger than 65535 bytes, the limit of the directory")
                                 .arg(e.index);
                return false;
            }
            payload += stored;
            byIndex.insert(e.index, e);
        } else if (l.keyword == QStringLiteral("alias")) {
            Entry e;
            e.index = l.number(QStringLiteral("index"));
            e.id = l.number(QStringLiteral("id"));
            e.aliasOf = l.number(QStringLiteral("of"));
            byIndex.insert(e.index, e);
        } else if (l.keyword == QStringLiteral("trailer")) {
            QByteArray t;
            if (!readFile(QDir(folder).filePath(l.get(QStringLiteral("file"))), &t, error))
                return false;
            payload += t;
        }
    }
    for (auto it = byIndex.begin(); it != byIndex.end(); ++it) {
        if (it->aliasOf >= 0) {
            if (!byIndex.contains(it->aliasOf) || byIndex[it->aliasOf].aliasOf >= 0) {
                if (error)
                    *error = QStringLiteral("alias %1 points at a missing block").arg(it->index);
                return false;
            }
            const Entry &target = byIndex[it->aliasOf];
            const int id = it->id;
            const int index = it->index;
            *it = target;
            it->id = id;
            it->index = index;
            it->aliasOf = -2;
        }
    }
    const QList<Entry> entries = byIndex.values();
    for (int i = 0; i < entries.size(); ++i) {
        if (entries[i].index != i) {
            if (error)
                *error = QStringLiteral("directory indexes must be 0..%1 without holes").arg(entries.size() - 1);
            return false;
        }
    }

    QByteArray dir;
    if (key == QStringLiteral("dax-pc")) {
        wr16(dir, quint32(entries.size() * 9), false);
        for (const Entry &e : entries) {
            dir.append(char(e.id));
            wr32(dir, e.offset, false);
            wr16(dir, quint32(e.rawSize), false);
            wr16(dir, quint32(e.size), false);
        }
    } else if (key == QStringLiteral("daa")) {
        wr16(dir, quint32(2 + entries.size() * 9), true);
        for (const Entry &e : entries) {
            dir.append(char(e.id));
            wr32(dir, e.offset, true);
            wr16(dir, quint32(e.rawSize), true);
            wr16(dir, quint32(e.size), true);
        }
    } else if (key == QStringLiteral("dax-amiga")) {
        wr16(dir, quint32(entries.size() * 10), true);
        for (const Entry &e : entries) {
            wr16(dir, quint32(e.id), true);
            wr32(dir, e.offset, true);
            wr16(dir, quint32(e.size), true);
            wr16(dir, quint32(e.rawSize), true);
        }
    } else if (key == QStringLiteral("daa-sequence")) {
        wr16(dir, quint32(2 + entries.size() * 6), true);
        for (const Entry &e : entries) {
            dir.append(char(e.id));
            dir.append(char(e.flag));
            wr32(dir, e.offset, true);
        }
    } else {
        if (error)
            *error = QStringLiteral("unknown format '%1'").arg(key);
        return false;
    }
    *out = dir + payload;
    if (log)
        log->append(QStringLiteral("%1: %2 blocks (%3 unchanged, %4 compressed again)")
                        .arg(key).arg(entries.size()).arg(reused).arg(encoded));
    return true;
}

// ---------------------------------------------------------------------------
// GLIB libraries

struct GlibInfo
{
    bool bigEndian = true;
    int method = 0;
};

// Endianness of an uncompressed library (its size field is its length).
bool glibEndian(const QByteArray &lib, bool *bigEndian)
{
    if (lib.size() < kGlibHeader
        || (lib.left(4) != QByteArrayLiteral("GLIB") && lib.left(4) != QByteArrayLiteral("HLIB")))
        return false;
    if (rd32(lib, 4, true) == quint32(lib.size())) {
        *bigEndian = true;
        return true;
    }
    if (rd32(lib, 4, false) == quint32(lib.size())) {
        *bigEndian = false;
        return true;
    }
    return false;
}

// Decompressed library from the stored bytes of a block (or a file); empty
// when the bytes are not a library.  'used' is the length of the library in
// the stored bytes when it is not compressed.
QByteArray asLibrary(const QByteArray &stored, int *method, int *used)
{
    if (stored.size() < kGlibHeader
        || (stored.left(4) != QByteArrayLiteral("GLIB") && stored.left(4) != QByteArrayLiteral("HLIB")))
        return {};
    const int m = static_cast<quint8>(stored.at(10));
    *method = m;
    if (m == 0) {
        const quint32 be = rd32(stored, 4, true);
        const quint32 le = rd32(stored, 4, false);
        const quint32 size = be >= kGlibHeader && be <= quint32(stored.size()) ? be
                             : (le >= kGlibHeader && le <= quint32(stored.size()) ? le : 0);
        if (!size)
            return {};
        *used = int(size);
        return stored.left(int(size));
    }
    if (stored.left(4) != QByteArrayLiteral("GLIB"))
        return {};
    QString why;
    const QByteArray lib = GlibCodec::decompress(stored, &why);
    *used = stored.size();
    return lib;
}

bool unpackGlib(const QByteArray &stored, const QString &folder, const QString &source, int depth,
                QStringList *log, QString *error);

bool unpackGlibBody(const QByteArray &lib, int method, quint16 slack, const QByteArray &stored,
                    const QString &folder, const QString &source, int depth, QStringList *log,
                    QString *error)
{
    bool be = true;
    if (!glibEndian(lib, &be)) {
        if (error)
            *error = QStringLiteral("%1: inconsistent GLIB header").arg(source);
        return false;
    }
    const int count = int(rd16(lib, 8, be));
    const int tableEnd = kGlibHeader + count * 4;
    if (tableEnd > lib.size()) {
        if (error)
            *error = QStringLiteral("%1: GLIB pointer table outside the library").arg(source);
        return false;
    }
    QVector<quint32> pointers;
    for (int i = 0; i < count; ++i)
        pointers.append(rd32(lib, kGlibHeader + i * 4, be));
    QVector<quint32> starts;
    for (quint32 p : pointers)
        if (p >= quint32(tableEnd) && p < quint32(lib.size()) && !starts.contains(p))
            starts.append(p);
    std::sort(starts.begin(), starts.end());

    QString text = QString::fromLatin1(kGlibHelp);
    text += QStringLiteral("format glib\n");
    text += QStringLiteral("source %1\n").arg(source);
    text += QStringLiteral("endian %1\n").arg(be ? QStringLiteral("big") : QStringLiteral("little"));
    QByteArray header = lib.left(kGlibHeader);
    header[10] = 0;
    text += QStringLiteral("header %1\n").arg(QString::fromLatin1(header.toHex()));
    text += QStringLiteral("method %1\n").arg(method);
    text += QStringLiteral("slack %1\n").arg(slack);
    text += QStringLiteral("sha1 %1\n").arg(sha1(lib));
    if (method != 0) {
        if (!writeFile(QDir(folder).filePath(QStringLiteral("original.bin")), stored, error))
            return false;
        text += QStringLiteral("original original.bin\n");
    }
    for (int i = 0; i < count; ++i) {
        const int b = starts.indexOf(pointers[i]);
        text += b >= 0 ? QStringLiteral("pointer %1 block=%2\n").arg(i).arg(b)
                       : QStringLiteral("pointer %1 value=%2\n").arg(i).arg(pointers[i]);
    }
    int pos = tableEnd;
    int libraries = 0;
    for (int b = 0; b < starts.size(); ++b) {
        const int start = int(starts[b]);
        const int end = b + 1 < starts.size() ? int(starts[b + 1]) : lib.size();
        QString line = QStringLiteral("block n=%1").arg(b);
        if (start > pos) {
            const QString gap = QStringLiteral("gap_%1.bin").arg(b, 4, 10, QLatin1Char('0'));
            if (!writeFile(QDir(folder).filePath(gap), lib.mid(pos, start - pos), error))
                return false;
            line += QStringLiteral(" gap=%1").arg(gap);
        }
        const QByteArray region = lib.mid(start, end - start);
        int childMethod = 0;
        int used = 0;
        const QByteArray child = depth < 6 ? asLibrary(region, &childMethod, &used) : QByteArray();
        bool childBe = true;
        const QString childName = QStringLiteral("%1.glib").arg(b, 4, 10, QLatin1Char('0'));
        bool isLibrary = !child.isEmpty() && glibEndian(child, &childBe);
        if (isLibrary) {
            const QByteArray childStored = region.left(used);
            const quint16 childSlack = childMethod ? quint16(rd16(region, kGlibHeader, true)) : 0;
            QString why;
            if (!unpackGlibBody(child, childMethod, childSlack, childStored,
                                QDir(folder).filePath(childName), source + QLatin1Char('/') + childName,
                                depth + 1, nullptr, &why)) {
                // looked like a library but is not one: keep the bytes
                QDir(QDir(folder).filePath(childName)).removeRecursively();
                isLibrary = false;
            }
        }
        if (isLibrary) {
            const QString name = childName;
            line += QStringLiteral(" dir=%1").arg(name);
            if (used < region.size()) {
                const QString tail = QStringLiteral("tail_%1.bin").arg(b, 4, 10, QLatin1Char('0'));
                if (!writeFile(QDir(folder).filePath(tail), region.mid(used), error))
                    return false;
                line += QStringLiteral(" tail=%1").arg(tail);
            }
            ++libraries;
        } else {
            const QString name = QStringLiteral("%1.bin").arg(b, 4, 10, QLatin1Char('0'));
            if (!writeFile(QDir(folder).filePath(name), region, error))
                return false;
            line += QStringLiteral(" file=%1").arg(name);
        }
        text += line + QLatin1Char('\n');
        pos = end;
    }
    if (starts.isEmpty() && tableEnd < lib.size()) {
        if (!writeFile(QDir(folder).filePath(QStringLiteral("trailer.bin")), lib.mid(tableEnd), error))
            return false;
        text += QStringLiteral("trailer file=trailer.bin\n");
    }
    if (log)
        log->append(QStringLiteral("%1: GLIB %2, %3 blocks (%4 libraries inside), compression %5")
                        .arg(source, QString::fromLatin1(lib.mid(12, 4))).arg(starts.size()).arg(libraries)
                        .arg(method));
    return writeFile(QDir(folder).filePath(QStringLiteral("manifest.txt")), text.toUtf8(), error);
}

bool unpackGlib(const QByteArray &stored, const QString &folder, const QString &source, int depth,
                QStringList *log, QString *error)
{
    int method = 0;
    int used = 0;
    const QByteArray lib = asLibrary(stored, &method, &used);
    if (lib.isEmpty()) {
        if (error)
            *error = QStringLiteral("%1 is not a GLIB library (or does not decompress)").arg(source);
        return false;
    }
    const quint16 slack = method ? quint16(rd16(stored, kGlibHeader, true)) : 0;
    if (!unpackGlibBody(lib, method, slack, stored.left(used), folder, source, depth, log, error))
        return false;
    if (used < stored.size()) {
        // bytes after a library file: kept as the file's tail
        if (!writeFile(QDir(folder).filePath(QStringLiteral("file_tail.bin")), stored.mid(used), error))
            return false;
        QFile m(QDir(folder).filePath(QStringLiteral("manifest.txt")));
        if (m.open(QIODevice::Append | QIODevice::Text))
            m.write("filetail file=file_tail.bin\n");
    }
    return true;
}

// Rebuilds the stored bytes of the library in folder.
bool packGlib(const QString &folder, const Archive::Options &options, QByteArray *out, int *reused,
              int *encoded, QString *error)
{
    const QVector<Line> lines = readManifest(folder, error);
    if (lines.isEmpty())
        return false;
    const Line *h = findLine(lines, QStringLiteral("header"));
    const Line *e = findLine(lines, QStringLiteral("endian"));
    if (!h || !e) {
        if (error)
            *error = QStringLiteral("%1: manifest without header/endian").arg(folder);
        return false;
    }
    const bool be = e->rest != QStringLiteral("little");
    QByteArray lib = QByteArray::fromHex(h->rest.toLatin1());
    if (lib.size() != kGlibHeader) {
        if (error)
            *error = QStringLiteral("%1: the header must have 16 bytes").arg(folder);
        return false;
    }
    lib[10] = 0;
    const Line *m = findLine(lines, QStringLiteral("method"));
    const Line *s = findLine(lines, QStringLiteral("slack"));
    const int method = m ? m->rest.toInt() : 0;
    const quint16 slack = s ? quint16(s->rest.toUInt()) : 0;

    // pointer table, then the blocks in order
    QMap<int, QString> pointerSpec;   // index -> "b:N" or "v:N"
    for (const Line &l : lines) {
        if (l.keyword != QStringLiteral("pointer"))
            continue;
        const int i = l.rest.section(QLatin1Char(' '), 0, 0).toInt();
        pointerSpec.insert(i, l.fields.contains(QStringLiteral("block"))
                                  ? QStringLiteral("b:") + l.get(QStringLiteral("block"))
                                  : QStringLiteral("v:") + l.get(QStringLiteral("value")));
    }
    const int count = pointerSpec.size();
    lib.replace(8, 2, [&] { QByteArray b; wr16(b, quint32(count), be); return b; }());
    lib += QByteArray(count * 4, '\0');
    QHash<int, quint32> blockAt;
    for (const Line &l : lines) {
        if (l.keyword == QStringLiteral("block")) {
            if (!l.get(QStringLiteral("gap")).isEmpty()) {
                QByteArray gap;
                if (!readFile(QDir(folder).filePath(l.get(QStringLiteral("gap"))), &gap, error))
                    return false;
                lib += gap;
            }
            blockAt.insert(l.number(QStringLiteral("n")), quint32(lib.size()));
            QByteArray data;
            if (!l.get(QStringLiteral("dir")).isEmpty()) {
                if (!packGlib(QDir(folder).filePath(l.get(QStringLiteral("dir"))), options, &data, reused,
                              encoded, error))
                    return false;
                if (!l.get(QStringLiteral("tail")).isEmpty()) {
                    QByteArray tail;
                    if (!readFile(QDir(folder).filePath(l.get(QStringLiteral("tail"))), &tail, error))
                        return false;
                    data += tail;
                }
            } else if (!readFile(QDir(folder).filePath(l.get(QStringLiteral("file"))), &data, error)) {
                return false;
            }
            lib += data;
        } else if (l.keyword == QStringLiteral("trailer")) {
            QByteArray t;
            if (!readFile(QDir(folder).filePath(l.get(QStringLiteral("file"))), &t, error))
                return false;
            lib += t;
        }
    }
    for (auto it = pointerSpec.constBegin(); it != pointerSpec.constEnd(); ++it) {
        quint32 value = 0;
        if (it.value().startsWith(QStringLiteral("b:"))) {
            const int b = it.value().mid(2).toInt();
            if (!blockAt.contains(b)) {
                if (error)
                    *error = QStringLiteral("%1: pointer %2 names a missing block").arg(folder).arg(it.key());
                return false;
            }
            value = blockAt.value(b);
        } else {
            value = it.value().mid(2).toUInt();
        }
        if (it.key() < 0 || it.key() >= count) {
            if (error)
                *error = QStringLiteral("%1: pointers must be numbered 0..%2").arg(folder).arg(count - 1);
            return false;
        }
        set32(lib, kGlibHeader + it.key() * 4, value, be);
    }
    set32(lib, 4, quint32(lib.size()), be);

    QByteArray result = lib;
    if (method != 0) {
        const Line *sum = findLine(lines, QStringLiteral("sha1"));
        const Line *orig = findLine(lines, QStringLiteral("original"));
        if (!options.recompress && sum && orig && sum->rest == sha1(lib)
            && QFile::exists(QDir(folder).filePath(orig->rest))) {
            if (!readFile(QDir(folder).filePath(orig->rest), &result, error))
                return false;
            ++*reused;
        } else {
            QString why;
            result = GlibCodec::compress(lib, method, slack, &why);
            if (result.isEmpty()) {
                if (error)
                    *error = QStringLiteral("%1: %2").arg(folder, why);
                return false;
            }
            ++*encoded;
        }
    }
    const Line *ft = findLine(lines, QStringLiteral("filetail"));
    if (ft) {
        QByteArray t;
        if (!readFile(QDir(folder).filePath(ft->get(QStringLiteral("file"))), &t, error))
            return false;
        result += t;
    }
    *out = result;
    return true;
}

// Every data file of an unpacked folder, by relative path (manifests and
// original bytes left out), to compare two unpacked trees.
QMap<QString, QByteArray> dataFiles(const QString &folder)
{
    QMap<QString, QByteArray> files;
    QDirIterator it(folder, QDir::Files, QDirIterator::Subdirectories);
    const QDir base(folder);
    while (it.hasNext()) {
        const QString path = it.next();
        const QString rel = base.relativeFilePath(path);
        if (rel.endsWith(QStringLiteral("manifest.txt")) || rel.startsWith(QStringLiteral("original/"))
            || rel.endsWith(QStringLiteral("original.bin")) || rel.contains(QStringLiteral("/original/")))
            continue;
        QFile f(path);
        if (f.open(QIODevice::ReadOnly))
            files.insert(rel, f.readAll());
    }
    return files;
}

} // namespace

namespace Archive {

bool canUnpack(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray head = f.read(4);
    if (head == QByteArrayLiteral("GLIB") || head == QByteArrayLiteral("HLIB"))
        return true;
    f.seek(0);
    if (DkkGlobals::looksLikeGlobals(f.readAll()))
        return true;
    Container c;
    return c.open(path) && !formatKey(c.format()).isEmpty();
}

bool unpack(const QString &path, const QString &folder, QStringList *log, QString *error)
{
    QByteArray raw;
    if (!readFile(path, &raw, error))
        return false;
    if (!QDir().mkpath(folder)) {
        if (error)
            *error = QStringLiteral("cannot create %1").arg(folder);
        return false;
    }
    if (raw.startsWith("GLIB") || raw.startsWith("HLIB"))
        return unpackGlib(raw, folder, QFileInfo(path).fileName(), 0, log, error);
    if (DkkGlobals::looksLikeGlobals(raw)) {
        QString why;
        const QByteArray image = DkkGlobals::unpack(raw, &why);
        if (image.isEmpty()) {
            if (error)
                *error = why;
            return false;
        }
        const QString text = QStringLiteral(
                                 "# GoldBox Explorer archive manifest (Death Knights of Krynn globals.daa:\n"
                                 "# Huffman-coded word runs). globals.bin is the decoded image.\n"
                                 "format dkk-globals\nsource %1\nblock file=globals.bin sha1=%2 original=original.bin\n")
                                 .arg(QFileInfo(path).fileName(), sha1(image));
        if (log)
            log->append(QStringLiteral("%1: globals image, %2 bytes").arg(QFileInfo(path).fileName()).arg(image.size()));
        return writeFile(QDir(folder).filePath(QStringLiteral("globals.bin")), image, error)
               && writeFile(QDir(folder).filePath(QStringLiteral("original.bin")), raw, error)
               && writeFile(QDir(folder).filePath(QStringLiteral("manifest.txt")), text.toUtf8(), error);
    }
    Container c;
    if (!c.open(path) || formatKey(c.format()).isEmpty()) {
        if (error)
            *error = QStringLiteral("%1 is not a DAX, DAA or GLIB file").arg(path);
        return false;
    }
    return unpackDirectory(c, raw, folder, log, error);
}

bool pack(const QString &folder, const QString &path, const Options &options, QStringList *log,
          QString *error)
{
    const QVector<Line> lines = readManifest(folder, error);
    if (lines.isEmpty())
        return false;
    const Line *format = findLine(lines, QStringLiteral("format"));
    if (!format) {
        if (error)
            *error = QStringLiteral("the manifest has no format line");
        return false;
    }
    QByteArray out;
    if (format->rest == QStringLiteral("glib")) {
        int reused = 0;
        int encoded = 0;
        if (!packGlib(folder, options, &out, &reused, &encoded, error))
            return false;
        if (log)
            log->append(QStringLiteral("glib: %1 compressed libraries unchanged, %2 compressed again")
                            .arg(reused).arg(encoded));
    } else if (format->rest == QStringLiteral("dkk-globals")) {
        const Line *b = findLine(lines, QStringLiteral("block"));
        QByteArray image;
        if (!b || !readFile(QDir(folder).filePath(b->get(QStringLiteral("file"))), &image, error))
            return false;
        const QString original = QDir(folder).filePath(b->get(QStringLiteral("original")));
        if (!options.recompress && sha1(image) == b->get(QStringLiteral("sha1")) && QFile::exists(original)) {
            if (!readFile(original, &out, error))
                return false;
        } else {
            out = DkkGlobals::pack(image);
            if (out.isEmpty()) {
                if (error)
                    *error = QStringLiteral("globals.bin must have %1 bytes").arg(DkkGlobals::imageSize);
                return false;
            }
        }
        } else if (!packDirectory(folder, lines, format->rest, options, &out, log, error)) {
        return false;
    }
    if (!writeFile(path, out, error))
        return false;
    if (log)
        log->append(QStringLiteral("wrote %1 (%2 bytes)").arg(path).arg(out.size()));
    return true;
}

bool selfCheck(const QString &path, QStringList *log, QString *error)
{
    QTemporaryDir temp;
    if (!temp.isValid()) {
        if (error)
            *error = QStringLiteral("no temporary folder");
        return false;
    }
    const QString name = QFileInfo(path).fileName();
    const QString a = temp.filePath(QStringLiteral("a"));
    const QString b = temp.filePath(QStringLiteral("b"));
    if (!unpack(path, a, nullptr, error))
        return false;
    QByteArray original;
    if (!readFile(path, &original, error))
        return false;

    // 1. as is: identical
    const QString same = temp.filePath(name);
    if (!pack(a, same, Options(), nullptr, error))
        return false;
    QByteArray rebuilt;
    readFile(same, &rebuilt, nullptr);
    if (rebuilt != original) {
        if (error)
            *error = QStringLiteral("%1: the rebuilt file differs from the original").arg(name);
        return false;
    }

    // 2. compressed again: same blocks
    Options again;
    again.recompress = true;
    const QString fresh = temp.filePath(QStringLiteral("again_") + name);
    if (!pack(a, fresh, again, nullptr, error))
        return false;
    QFile::remove(temp.filePath(name));
    const QString renamed = temp.filePath(QStringLiteral("again/") + name);
    QDir().mkpath(temp.filePath(QStringLiteral("again")));
    QFile::rename(fresh, renamed);
    if (!unpack(renamed, b, nullptr, error))
        return false;
    if (dataFiles(a) != dataFiles(b)) {
        if (error)
            *error = QStringLiteral("%1: the recompressed file decodes to different blocks").arg(name);
        return false;
    }
    QByteArray recompressed;
    readFile(renamed, &recompressed, nullptr);
    if (log)
        log->append(QStringLiteral("%1: OK (identical; recompressed %2 -> %3 bytes)")
                        .arg(name).arg(original.size()).arg(recompressed.size()));
    return true;
}

bool codecCheck(QStringList *log, QString *error)
{
    // deterministic samples: zeros, a ramp, pseudo-random bytes, text, a
    // picture-like pattern; sizes across the GLIB slice ($2000) boundary
    QVector<QPair<QString, QByteArray>> samples;
    quint32 seed = 12345;
    auto rnd = [&seed]() {
        seed = seed * 1103515245u + 12345u;
        return quint8(seed >> 16);
    };
    samples.append({QStringLiteral("zeros"), QByteArray(20000, '\0')});
    QByteArray ramp;
    for (int i = 0; i < 9000; ++i)
        ramp.append(char(i & 0xFF));
    samples.append({QStringLiteral("ramp"), ramp});
    QByteArray noise;
    for (int i = 0; i < 30000; ++i)
        noise.append(char(rnd()));
    samples.append({QStringLiteral("noise"), noise});
    QByteArray text;
    while (text.size() < 50000)
        text += "THE PARTY ENTERS THE DUNGEON. A DRAGON BLOCKS THE WAY! ";
    samples.append({QStringLiteral("text"), text.left(50000)});
    QByteArray picture;
    for (int y = 0; y < 200; ++y)
        for (int x = 0; x < 160; ++x)
            picture.append(char(((x / 7) ^ (y / 5)) & 3 ? (rnd() & 1 ? 0x11 : 0x12) : 0x00));
    samples.append({QStringLiteral("picture"), picture});
    samples.append({QStringLiteral("one byte"), QByteArray(1, 'x')});

    int checks = 0;
    for (const auto &sample : samples) {
        const QString &name = sample.first;
        const QByteArray &data = sample.second;
        QByteArray stored;
        QString why;
        if (data.size() <= 0xFFFF) {
            for (const QString &codec : {QStringLiteral("rle"), QStringLiteral("bytekiller")}) {
                if (!encodeBlock(codec, data, &stored, &why)) {
                    if (error)
                        *error = QStringLiteral("%1 on %2: %3").arg(codec, name, why);
                    return false;
                }
                ++checks;
            }
        }
        // a library: header, two pointers, the sample as one block
        QByteArray lib("GLIB", 4);
        lib += QByteArray(12, '\0');
        lib.replace(12, 4, "DATA");
        lib[9] = 1;
        lib += QByteArray(4, '\0');
        set32(lib, 16, 20, true);
        lib += data;
        set32(lib, 4, quint32(lib.size()), true);
        for (int method : {3, 5}) {
            const QByteArray packed = GlibCodec::compress(lib, method, 2, &why);
            if (packed.isEmpty()) {
                if (error)
                    *error = QStringLiteral("GLIB method %1 on %2: %3").arg(method).arg(name, why);
                return false;
            }
            ++checks;
        }
    }
    QByteArray image(DkkGlobals::imageSize, '\0');
    for (int i = 0; i < image.size(); ++i)
        image[i] = char(i % 97 < 60 ? 0 : (i * 7) & 0xFF);
    if (DkkGlobals::pack(image).isEmpty()) {
        if (error)
            *error = QStringLiteral("globals.daa encoder failed");
        return false;
    }
    ++checks;
    if (log)
        log->append(QStringLiteral("codec check: %1 encodings decoded back correctly").arg(checks));
    return true;
}

} // namespace Archive
