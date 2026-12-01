#pragma once

#include <QString>
#include <QStringList>

// Unpacking ("decompile") and packing ("compile") of the multi-block files of
// the Gold Box games:
//   - DAX with the little-endian 9-byte directory and SSI RLE (DOS, Champions
//     and Death Knights of Krynn on the Amiga);
//   - Amiga DAX with the big-endian 10-byte directory and ByteKiller (Pool of
//     Radiance);
//   - Amiga DAA (big-endian 9-byte directory, SSI RLE) and DAA picture
//     sequences (6-byte directory, the blocks are kept as they are);
//   - GLIB libraries (.GLB, .TLB) of the later games, compressed or not
//     (methods 3 and 5), with libraries inside libraries.
//
// unpack() writes a folder: manifest.txt (the format and the directory, one
// line per block), one file per block with its decoded bytes, and a
// subfolder per library inside a library.  The original stored bytes go to
// the "original" subfolder (and original.bin for a compressed library).
//
// pack() rebuilds the file from such a folder.  A block whose file is
// unchanged (same SHA-1 as at unpack) keeps its original stored bytes, so an
// untouched folder gives back the original file byte for byte; a changed
// block is compressed again with the codec of its entry, and every encoded
// block is decoded again and compared before the file is written.  The
// manifest can be edited (for example to add a block line); its format is
// described at the top of each manifest.
namespace Archive {

struct Options
{
    bool recompress = false;   // ignore the original stored bytes
};

// True when unpack() understands the file.
bool canUnpack(const QString &path);

bool unpack(const QString &path, const QString &folder, QStringList *log, QString *error);
bool pack(const QString &folder, const QString &path, const Options &options, QStringList *log,
          QString *error);

// Unpacks into a temporary folder, packs back as is (must be identical) and
// with every block compressed again (must decode to the same blocks).
bool selfCheck(const QString &path, QStringList *log, QString *error);

// Every encoder (SSI RLE, ByteKiller, GLIB methods 3 and 5, globals.daa) on
// generated data, decoded back and compared; no game files needed.
bool codecCheck(QStringList *log, QString *error);

} // namespace Archive
