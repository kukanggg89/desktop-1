/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QTemporaryDir>
#include <QtTest>

#include <zlib.h>

#include "archive/anonymizer.h"
#include "archive/debugarchiveanonymizer.h"
#include "common/syncjournaldb.h"
#include "common/syncjournalfilerecord.h"

#include <algorithm>
#include <array>
#include <limits>
#include <memory>

using namespace OCC;
using namespace Qt::StringLiterals;

namespace
{
// Small on purpose, the suite runs these in debug builds. A journal of 10 * (1 + 10 * (1 + 20)) = 2110 entries.
// Time grows with the amount of text, so the differences between the rows are the same at a larger size.
constexpr auto benchmarkFolderCount = 10;
constexpr auto benchmarkSubfolderCount = 10;
constexpr auto benchmarkFilesPerSubfolder = 20;
constexpr auto benchmarkLogLineCount = 2000;
constexpr auto largeLogNameCount = 20000; // the manual large log test seeds as many names as a big journal holds
constexpr auto lockedReadRepeats = 7; // the shortest of several runs is the least disturbed by other work
constexpr auto maxLockedReadRatio = 0.9; // release builds measure about 0.6, debug builds about 0.2

enum class JournalStep {
    SeedInCallback, // what the debug archive did before: seed names while the journal is locked
    CopyBytesInCallback, // the locked part today: copy the names only
    SeedAfterRead, // the part that now runs after the lock is released
};

enum class SeedLevel {
    Nothing,
    FewSeeds,
    ManyNames,
};

QStringList benchmarkLogContent()
{
    QStringList logLines;
    logLines.reserve(benchmarkLogLineCount);
    for (auto lineIndex = 0; lineIndex < benchmarkLogLineCount; ++lineIndex) {
        logLines.append(
            u"2026-12-01 10:00:00.123 [ info nextcloud.sync.engine ]: Discovered /home/user/Documents/report-%1.txt "
            "from 192.168.1.%2 at https://cloud.example.com/remote.php/dav/files/user/report-%1.txt in 12 ms"_s.arg(lineIndex)
                .arg(lineIndex % 250));
    }
    return logLines;
}

void seedForBenchmark(Anonymizer &anonymizer, const SeedLevel seedLevel, const int nameCount = benchmarkLogLineCount)
{
    if (seedLevel == SeedLevel::Nothing) {
        return;
    }
    anonymizer.seedUser(u"user"_s);
    anonymizer.seedServer(u"https://cloud.example.com"_s);
    anonymizer.seedPath(u"/home/user/Documents"_s);
    if (seedLevel == SeedLevel::ManyNames) {
        for (auto nameIndex = 0; nameIndex < nameCount; ++nameIndex) {
            anonymizer.seedName(u"report-%1.txt"_s.arg(nameIndex), false);
        }
    }
}

constexpr qint64 bytesPerMegabyte = 1024 * 1024;
constexpr qint64 largeLogBlockBytes = bytesPerMegabyte;
constexpr auto largeLogLongLineEvery = 10; // debug logs hold long dumps between short lines
constexpr auto largeLogQuietLinesPerCycle = 3;
constexpr auto largeLogLongLineItems = 30;
constexpr qint64 largeLogCheckedBytes = bytesPerMegabyte;

// A mix of what a --logdebug log holds: lines with names, lines without and long dumps of many names.
QByteArray largeLogLine(const qint64 lineIndex)
{
    const auto nameIndex = lineIndex % largeLogNameCount;
    const auto position = lineIndex % largeLogLongLineEvery;
    if (position == 0) {
        QString longLine = u"2026-12-01 10:00:00.123 [ debug nextcloud.sync.discovery ]: Dump of the discovered items:"_s;
        for (auto itemIndex = 0; itemIndex < largeLogLongLineItems; ++itemIndex) {
            longLine += u" item path=/home/user/Documents/report-%1.txt etag=abc123 owner=user"_s.arg((nameIndex + itemIndex) % largeLogNameCount);
        }
        return longLine.toUtf8() + '\n';
    }
    if (position <= largeLogQuietLinesPerCycle) {
        return "2026-12-01 10:00:00.123 [ debug nextcloud.gui.folder ]: Folder status changed to SyncRunning after 42 ms\n";
    }
    return u"2026-12-01 10:00:00.123 [ info nextcloud.sync.engine ]: Discovered /home/user/Documents/report-%1.txt "
           "from 192.168.1.%2 at https://cloud.example.com/remote.php/dav/files/user/report-%1.txt in 12 ms\n"_s.arg(nameIndex)
               .arg(lineIndex % 250)
               .toUtf8();
}

bool writeLargeLog(const QString &path, const qint64 targetBytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    QByteArray block;
    block.reserve(static_cast<qsizetype>(largeLogBlockBytes) + 8192);
    qint64 writtenBytes = 0;
    for (qint64 lineIndex = 0; writtenBytes + block.size() < targetBytes; ++lineIndex) {
        block += largeLogLine(lineIndex);
        if (block.size() >= largeLogBlockBytes) {
            if (file.write(block) != block.size()) {
                return false;
            }
            writtenBytes += block.size();
            block.clear();
        }
    }
    return block.isEmpty() || file.write(block) == block.size();
}

bool compressFile(const QString &sourcePath, const QString &gzipPath)
{
    QFile sourceFile(sourcePath);
    const auto gzipFile = gzopen(gzipPath.toUtf8().constData(), "wb1"); // fastest level, the content is not what is measured
    if (!sourceFile.open(QIODevice::ReadOnly) || !gzipFile) {
        return false;
    }
    auto succeeded = true;
    while (succeeded && !sourceFile.atEnd()) {
        const auto chunk = sourceFile.read(largeLogBlockBytes);
        succeeded = gzwrite(gzipFile, chunk.constData(), static_cast<unsigned>(chunk.size())) == chunk.size();
    }
    return gzclose(gzipFile) == Z_OK && succeeded;
}

// The highest resident memory of the process so far, or -1 where this is not available.
qint64 peakResidentMegabytes()
{
#ifdef Q_OS_LINUX
    QFile status(u"/proc/self/status"_s);
    if (status.open(QIODevice::ReadOnly)) {
        for (const auto &line : status.readAll().split('\n')) {
            if (line.startsWith("VmHWM:")) {
                return line.mid(QByteArrayView("VmHWM:").size()).trimmed().split(' ').first().toLongLong() / 1024;
            }
        }
    }
#endif
    return -1;
}

bool addJournalRecord(SyncJournalDb &journal, const QByteArray &path, const bool isDirectory, const quint64 inode)
{
    SyncJournalFileRecord record;
    record._path = path;
    record._inode = inode;
    record._modtime = 123456789;
    record._type = isDirectory ? ItemTypeDirectory : ItemTypeFile;
    record._etag = "etag";
    record._fileId = "id" + QByteArray::number(inode);
    record._fileSize = 1;
    record._remotePerm = RemotePermissions::fromDbValue("RW");
    return static_cast<bool>(journal.setFileRecord(record));
}

bool fillBenchmarkJournal(SyncJournalDb &journal)
{
    quint64 inode = 1;
    for (auto folderIndex = 0; folderIndex < benchmarkFolderCount; ++folderIndex) {
        const auto folderPath = "folder-" + QByteArray::number(folderIndex);
        if (!addJournalRecord(journal, folderPath, true, inode++)) {
            return false;
        }
        for (auto subfolderIndex = 0; subfolderIndex < benchmarkSubfolderCount; ++subfolderIndex) {
            const auto subfolderPath = folderPath + "/sub-" + QByteArray::number(subfolderIndex);
            if (!addJournalRecord(journal, subfolderPath, true, inode++)) {
                return false;
            }
            for (auto fileIndex = 0; fileIndex < benchmarkFilesPerSubfolder; ++fileIndex) {
                // Unique names, like a real journal, so seeding cannot reuse an earlier name.
                const auto filePath = subfolderPath + "/document-" + QByteArray::number(inode) + ".txt";
                if (!addJournalRecord(journal, filePath, false, inode++)) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool writeText(const QString &path, const QString &content)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    return file.write(content.toUtf8()) == content.toUtf8().size();
}

QString readText(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QString::fromUtf8(file.readAll());
}

gzFile openGzipFile(const QString &path, const char *mode)
{
#ifdef Q_OS_WIN
    return gzopen_w(reinterpret_cast<const wchar_t *>(path.utf16()), mode);
#else
    return gzopen(path.toUtf8().constData(), mode);
#endif
}

QByteArray readGzip(const QString &path)
{
    const auto gzipFile = openGzipFile(path, "rb");
    if (!gzipFile) {
        return {};
    }
    QByteArray content;
    std::array<char, 4096> buffer{};
    for (auto bytesRead = gzread(gzipFile, buffer.data(), static_cast<unsigned>(buffer.size())); bytesRead > 0;
         bytesRead = gzread(gzipFile, buffer.data(), static_cast<unsigned>(buffer.size()))) {
        content.append(buffer.data(), bytesRead);
    }
    gzclose(gzipFile);
    return content;
}

bool writeGzip(const QString &path, const QString &content)
{
    const auto gzipFile = openGzipFile(path, "wb");
    if (!gzipFile) {
        return false;
    }
    const auto utf8Bytes = content.toUtf8();
    const auto bytesWritten = gzwrite(gzipFile, utf8Bytes.constData(), static_cast<unsigned>(utf8Bytes.size()));
    gzclose(gzipFile);
    return bytesWritten == static_cast<int>(utf8Bytes.size());
}
}

class TestDebugArchiveAnonymizer : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testAnonymizePlainLog()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(QStringLiteral("nextcloud.log"));
        const auto destinationPath = temporaryDir.filePath(QStringLiteral("out.log"));
        QVERIFY(writeText(sourcePath, QStringLiteral("sync for username at https://cloud.example.com from 192.168.1.5\n")));

        Anonymizer anonymizer;
        anonymizer.seedUser(QStringLiteral("username"));
        anonymizer.seedServer(QStringLiteral("https://cloud.example.com"));

        QVERIFY(DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath));
        const auto outputText = readText(destinationPath);
        QVERIFY(!outputText.contains(QLatin1String("username")));
        QVERIFY(!outputText.contains(QLatin1String("cloud.example.com")));
        QVERIFY(!outputText.contains(QLatin1String("192.168.1.5")));
        QVERIFY(outputText.contains(QLatin1String("user1")));
        QVERIFY(outputText.contains(QLatin1String("server1.example")));
        QVERIFY(outputText.contains(QLatin1String("127.0.0.1")));
    }

    void testAnonymizeGzipLog()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(QStringLiteral("nextcloud.log.1.gz"));
        const auto destinationPath = temporaryDir.filePath(QStringLiteral("out.log"));
        QVERIFY(writeGzip(sourcePath, QStringLiteral("rotated line for username at https://cloud.example.com\n")));

        Anonymizer anonymizer;
        anonymizer.seedUser(QStringLiteral("username"));
        anonymizer.seedServer(QStringLiteral("https://cloud.example.com"));

        QVERIFY(DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath));
        const auto outputText = readText(destinationPath);
        QVERIFY(!outputText.contains(QLatin1String("username")));
        QVERIFY(!outputText.contains(QLatin1String("cloud.example.com")));
        QVERIFY(outputText.contains(QLatin1String("user1")));
        QVERIFY(outputText.contains(QLatin1String("server1.example")));
    }

    void testGzipLongLineKeepsMultibyteCharacter()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(QStringLiteral("long.log.gz"));
        const auto destinationPath = temporaryDir.filePath(QStringLiteral("out.log"));
        // gzgets reads at most 8191 bytes, so the two byte character below is split across the first two chunks.
        const auto longLine = QString(8190, QLatin1Char('a')) + QStringLiteral("é username\n");
        QVERIFY(writeGzip(sourcePath, longLine));

        Anonymizer anonymizer;
        anonymizer.seedUser(QStringLiteral("username"));

        QVERIFY(DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath));
        const auto outputText = readText(destinationPath);
        QVERIFY(outputText.contains(QStringLiteral("é user1")));
        QVERIFY(!outputText.contains(QChar(0xFFFD)));
    }

    void testTruncatedGzipLogFails()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(QStringLiteral("truncated.log.gz"));
        const auto destinationPath = temporaryDir.filePath(QStringLiteral("out.log"));
        QString content;
        for (auto lineNumber = 0; lineNumber < 20000; ++lineNumber) {
            content += QStringLiteral("line %1 value %2\n").arg(lineNumber).arg(lineNumber * 7919);
        }
        QVERIFY(writeGzip(sourcePath, content));

        QFile gzipFile(sourcePath);
        QVERIFY(gzipFile.resize(gzipFile.size() / 2));

        Anonymizer anonymizer;
        QVERIFY(!DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath));
        QVERIFY(!QFileInfo::exists(destinationPath));
    }

    void testConfigDropsCredentialsAndPseudonymizes()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(QStringLiteral("nextcloud.cfg"));
        const auto destinationPath = temporaryDir.filePath(QStringLiteral("out.cfg"));
        const auto content = QStringLiteral(
            "[Accounts]\n"
            "0\\url=https://cloud.example.com\n"
            "0\\dav_user=username\n"
            "0\\password=SuperSecret123\n"
            "0\\clientSecret=abcdef\n"
            "0\\http_oauth_access_token=zzz\n");
        QVERIFY(writeText(sourcePath, content));

        Anonymizer anonymizer;
        anonymizer.seedUser(QStringLiteral("username"));
        anonymizer.seedServer(QStringLiteral("https://cloud.example.com"));

        QVERIFY(DebugArchiveAnonymizer::anonymizeConfigFile(anonymizer, sourcePath, destinationPath));
        const auto outputText = readText(destinationPath);
        QVERIFY(outputText.contains(QLatin1String("server1.example")));
        QVERIFY(outputText.contains(QLatin1String("user1")));
        QVERIFY(!outputText.contains(QLatin1String("username")));
        QVERIFY(!outputText.contains(QLatin1String("cloud.example.com")));
        QVERIFY(!outputText.contains(QLatin1String("SuperSecret123")));
        QVERIFY(!outputText.contains(QLatin1String("abcdef")));
        QVERIFY(!outputText.contains(QLatin1String("zzz")));
    }

    void testConfigDropsBinaryBlobValues()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(QStringLiteral("nextcloud.cfg"));
        const auto destinationPath = temporaryDir.filePath(QStringLiteral("out.cfg"));
        // The bookmark embeds the real home path in bytes, so it must be dropped rather than scrubbed.
        const auto content = QStringLiteral(
            "[Accounts]\n"
            "0\\dav_user=username\n"
            "0\\Folders\\1\\securityScopedBookmarkData=\"@ByteArray(book\\0\\0Users\\0\\0secretuser\\0\\0)\"\n"
            "0\\account_uuid=@Variant(\\0\\0\\0\\x7fQUuid)\n");
        QVERIFY(writeText(sourcePath, content));

        Anonymizer anonymizer;
        anonymizer.seedUser(QStringLiteral("username"));

        QVERIFY(DebugArchiveAnonymizer::anonymizeConfigFile(anonymizer, sourcePath, destinationPath));
        const auto outputText = readText(destinationPath);
        QVERIFY(outputText.contains(QLatin1String("user1")));
        QVERIFY(!outputText.contains(QLatin1String("securityScopedBookmarkData")));
        QVERIFY(!outputText.contains(QLatin1String("secretuser")));
        QVERIFY(!outputText.contains(QLatin1String("@ByteArray")));
        QVERIFY(!outputText.contains(QLatin1String("@Variant")));
    }

    void testWriteLookupTable()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto destinationPath = temporaryDir.filePath(QStringLiteral("archive-lookup.txt"));

        Anonymizer anonymizer;
        anonymizer.seedUser(QStringLiteral("username"));
        QCOMPARE(anonymizer.anonymizeText(QStringLiteral("username")), QStringLiteral("user1"));

        QVERIFY(DebugArchiveAnonymizer::writeLookupTable(anonymizer, destinationPath));
        const auto outputText = readText(destinationPath);
        QVERIFY(outputText.contains(QLatin1String("username")));
        QVERIFY(outputText.contains(QLatin1String("user1")));
    }

    void testAnonymizeLogToGzipDestination_data()
    {
        QTest::addColumn<bool>("gzipSource");
        QTest::newRow("plain source") << false;
        QTest::newRow("gzip source") << true;
    }

    void testAnonymizeLogToGzipDestination()
    {
        QFETCH(bool, gzipSource);
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(gzipSource ? u"nextcloud.log.gz"_s : u"nextcloud.log"_s);
        const auto destinationPath = temporaryDir.filePath(u"out.log.gz"_s);
        const auto logContent = u"sync for username at https://cloud.example.com\nsecond line from 192.168.1.5 caf\u00e9\n"_s;
        QVERIFY(gzipSource ? writeGzip(sourcePath, logContent) : writeText(sourcePath, logContent));

        Anonymizer anonymizer;
        anonymizer.seedUser(u"username"_s);
        anonymizer.seedServer(u"https://cloud.example.com"_s);

        QVERIFY(DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath));
        // The file is gzip, not plain text: the magic bytes identify it.
        QFile destinationFile(destinationPath);
        QVERIFY(destinationFile.open(QIODevice::ReadOnly));
        QCOMPARE(destinationFile.read(2), QByteArray("\x1f\x8b"));

        const auto outputText = QString::fromUtf8(readGzip(destinationPath));
        QVERIFY(!outputText.contains(u"username"_s));
        QVERIFY(!outputText.contains(u"cloud.example.com"_s));
        QVERIFY(!outputText.contains(u"192.168.1.5"_s));
        QVERIFY(outputText.contains(u"user1"_s));
        QVERIFY(outputText.endsWith(u"caf\u00e9\n"_s));
        QCOMPARE(outputText.count(u'\n'), 2);
    }

    void testAnonymizeLogToGzipDestinationFailsForMissingSource()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto destinationPath = temporaryDir.filePath(u"out.log.gz"_s);
        Anonymizer anonymizer;
        QVERIFY(!DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, temporaryDir.filePath(u"does-not-exist.log"_s), destinationPath));
        QVERIFY(!QFileInfo::exists(destinationPath));
    }

    void testAnonymizeLogToGzipDestinationFailsForTruncatedSource()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(u"truncated.log.gz"_s);
        const auto destinationPath = temporaryDir.filePath(u"out.log.gz"_s);
        QString content;
        for (auto lineNumber = 0; lineNumber < 20000; ++lineNumber) {
            content += u"line %1 value %2\n"_s.arg(lineNumber).arg(lineNumber * 7919);
        }
        QVERIFY(writeGzip(sourcePath, content));
        QFile gzipFile(sourcePath);
        QVERIFY(gzipFile.resize(gzipFile.size() / 2));

        Anonymizer anonymizer;
        QVERIFY(!DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath));
        QVERIFY(!QFileInfo::exists(destinationPath)); // no partial log is left in the staging folder
    }

    // On Windows a non ASCII user name puts the temporary and log folders under such a path.
    void testAnonymizeLogInNonAsciiDirectory()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto directoryPath = temporaryDir.filePath(u"Müller 日本語"_s);
        QVERIFY(QDir().mkpath(directoryPath));
        const auto sourcePath = directoryPath + u"/nextcloud.log.gz"_s;
        const auto destinationPath = directoryPath + u"/out.log.gz"_s;
        QVERIFY(writeGzip(sourcePath, u"sync for username\n"_s));

        Anonymizer anonymizer;
        anonymizer.seedUser(u"username"_s);

        QVERIFY(DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath));
        QCOMPARE(QString::fromUtf8(readGzip(destinationPath)), u"sync for user1\n"_s);
    }

    void testMissingSourceFails()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        Anonymizer anonymizer;
        QVERIFY(!DebugArchiveAnonymizer::anonymizeLogFile(anonymizer,
                                                          temporaryDir.filePath(QStringLiteral("does-not-exist.log")),
                                                          temporaryDir.filePath(QStringLiteral("out.log"))));
    }

    void testReadJournalNames()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        SyncJournalDb journal(temporaryDir.filePath(u"sync.db"_s));
        QVERIFY(addJournalRecord(journal, "docs", true, 1));
        QVERIFY(addJournalRecord(journal, "docs/report.txt", false, 2));
        QVERIFY(addJournalRecord(journal, "docs/sub", true, 3));
        QVERIFY(addJournalRecord(journal, "docs/sub/deep.png", false, 4));
        QVERIFY(addJournalRecord(journal, "top.txt", false, 5));

        QList<DebugArchiveAnonymizer::JournalName> journalNames;
        QVERIFY(DebugArchiveAnonymizer::readJournalNames(journal, journalNames));

        QMap<QByteArray, bool> isDirectoryByName;
        for (const auto &journalName : journalNames) {
            isDirectoryByName.insert(journalName.name, journalName.isDirectory);
        }
        const QMap<QByteArray, bool> expectedNames{{"docs", true}, {"report.txt", false}, {"sub", true}, {"deep.png", false}, {"top.txt", false}};
        QCOMPARE(journalNames.size(), expectedNames.size());
        QCOMPARE(isDirectoryByName, expectedNames);
    }

    void testReadJournalNamesFromEmptyJournal()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        SyncJournalDb journal(temporaryDir.filePath(u"sync.db"_s));

        QList<DebugArchiveAnonymizer::JournalName> journalNames;
        QVERIFY(DebugArchiveAnonymizer::readJournalNames(journal, journalNames));
        QVERIFY(journalNames.isEmpty());
    }

    void testSeedJournalNames()
    {
        const QList<DebugArchiveAnonymizer::JournalName> journalNames{
            {"docs", true},
            {"report.txt", false},
            {QStringLiteral("日本語.txt").toUtf8(), false},
        };

        Anonymizer anonymizer;
        DebugArchiveAnonymizer::seedJournalNames(anonymizer, journalNames);

        QCOMPARE(anonymizer.anonymizeText(u"open docs/report.txt"_s), u"open dir_1/file_1.txt"_s);
        QCOMPARE(anonymizer.anonymizeText(u"see 日本語.txt now"_s), u"see file_2.txt now"_s);
    }

    void testSeedNamesReadFromJournal()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        SyncJournalDb journal(temporaryDir.filePath(u"sync.db"_s));
        QVERIFY(addJournalRecord(journal, "Projects", true, 1));
        QVERIFY(addJournalRecord(journal, "Projects/plan.docx", false, 2));

        QList<DebugArchiveAnonymizer::JournalName> journalNames;
        QVERIFY(DebugArchiveAnonymizer::readJournalNames(journal, journalNames));
        Anonymizer anonymizer;
        DebugArchiveAnonymizer::seedJournalNames(anonymizer, journalNames);

        QCOMPARE(anonymizer.anonymizeText(u"sync Projects/plan.docx done"_s), u"sync dir_1/file_1.docx done"_s);
    }

    // Guards the change that keeps the journal locked only while bytes are copied. It compares two runs
    // of the same process, so it holds in debug and release builds without a fixed time limit.
    void testJournalReadLocksShorterThanSeedingInCallback()
    {
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        SyncJournalDb journal(temporaryDir.filePath(u"sync.db"_s));
        QVERIFY(fillBenchmarkJournal(journal));

        const auto shortestRunNanoseconds = [](const auto &step) {
            auto shortestNanoseconds = std::numeric_limits<qint64>::max();
            for (auto repeat = 0; repeat < lockedReadRepeats; ++repeat) {
                QElapsedTimer timer;
                timer.start();
                step();
                shortestNanoseconds = std::min(shortestNanoseconds, timer.nsecsElapsed());
            }
            return shortestNanoseconds;
        };

        auto readsSucceeded = true;
        const auto seedInCallbackNanoseconds = shortestRunNanoseconds([&journal, &readsSucceeded]() {
            Anonymizer anonymizer;
            readsSucceeded = journal.getFilesBelowPath({}, [&anonymizer](const SyncJournalFileRecord &record) {
                const auto path = QString::fromUtf8(record._path);
                anonymizer.seedName(path.mid(path.lastIndexOf(u'/') + 1), record.isDirectory());
            }) && readsSucceeded;
        });
        const auto copyOnlyNanoseconds = shortestRunNanoseconds([&journal, &readsSucceeded]() {
            QList<DebugArchiveAnonymizer::JournalName> journalNames;
            readsSucceeded = DebugArchiveAnonymizer::readJournalNames(journal, journalNames) && readsSucceeded;
        });
        QVERIFY(readsSucceeded);

        QVERIFY2(static_cast<double>(copyOnlyNanoseconds) < static_cast<double>(seedInCallbackNanoseconds) * maxLockedReadRatio,
                 qPrintable(
                     u"locked read took %1 ns when copying and %2 ns when seeding in the callback"_s.arg(copyOnlyNanoseconds).arg(seedInCallbackNanoseconds)));
    }

    // Measures how long the journal stays locked. Run with `-vb` or read the "msecs per iteration" lines.
    void benchmarkJournalNames_data()
    {
        QTest::addColumn<int>("step");
        QTest::newRow("locked, before: seed names in the callback") << static_cast<int>(JournalStep::SeedInCallback);
        QTest::newRow("locked, now: copy names in the callback") << static_cast<int>(JournalStep::CopyBytesInCallback);
        QTest::newRow("not locked, now: seed the copied names") << static_cast<int>(JournalStep::SeedAfterRead);
    }

    void benchmarkJournalNames()
    {
        QFETCH(int, step);
        constexpr auto expectedNameCount = benchmarkFolderCount * (1 + benchmarkSubfolderCount * (1 + benchmarkFilesPerSubfolder));

        if (!_benchmarkJournal) {
            QVERIFY(_benchmarkJournalDirectory.isValid());
            _benchmarkJournal = std::make_unique<SyncJournalDb>(_benchmarkJournalDirectory.filePath(u"benchmark.db"_s));
            QVERIFY(fillBenchmarkJournal(*_benchmarkJournal));
        }

        QList<DebugArchiveAnonymizer::JournalName> journalNames;
        QVERIFY(DebugArchiveAnonymizer::readJournalNames(*_benchmarkJournal, journalNames));
        QCOMPARE(static_cast<int>(journalNames.size()), expectedNameCount);

        auto stepSucceeded = true;
        switch (static_cast<JournalStep>(step)) {
        case JournalStep::SeedInCallback:
            QBENCHMARK {
                Anonymizer anonymizer;
                stepSucceeded = _benchmarkJournal->getFilesBelowPath({}, [&anonymizer](const SyncJournalFileRecord &record) {
                    const auto path = QString::fromUtf8(record._path);
                    anonymizer.seedName(path.mid(path.lastIndexOf(u'/') + 1), record.isDirectory());
                });
            }
            break;
        case JournalStep::CopyBytesInCallback:
            QBENCHMARK {
                QList<DebugArchiveAnonymizer::JournalName> copiedNames;
                stepSucceeded = DebugArchiveAnonymizer::readJournalNames(*_benchmarkJournal, copiedNames);
            }
            break;
        case JournalStep::SeedAfterRead:
            QBENCHMARK {
                Anonymizer anonymizer;
                DebugArchiveAnonymizer::seedJournalNames(anonymizer, journalNames);
            }
            break;
        }
        QVERIFY(stepSucceeded);
    }

    // Measures where the time goes when a log is anonymized. The rows add one cost at a time:
    // the IP passes alone, the name matcher with a few seeds, and the matcher with a seed per journal entry.
    void benchmarkAnonymizeLogFile_data()
    {
        QTest::addColumn<int>("seedLevel");
        QTest::newRow("1 IP passes only, nothing seeded") << static_cast<int>(SeedLevel::Nothing);
        QTest::newRow("2 user, server and path seeded") << static_cast<int>(SeedLevel::FewSeeds);
        QTest::newRow("3 plus one seeded name per log line") << static_cast<int>(SeedLevel::ManyNames);
    }

    void benchmarkAnonymizeLogFile()
    {
        QFETCH(int, seedLevel);
        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto sourcePath = temporaryDir.filePath(u"nextcloud.log"_s);
        const auto destinationPath = temporaryDir.filePath(u"out.log"_s);
        QVERIFY(writeText(sourcePath, benchmarkLogContent().join(u'\n') + u'\n'));

        // Seeding happens once, so the benchmark measures the log processing only.
        Anonymizer anonymizer;
        seedForBenchmark(anonymizer, static_cast<SeedLevel>(seedLevel));

        auto anonymized = false;
        QBENCHMARK {
            anonymized = DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath);
        }
        QVERIFY(anonymized);
    }

    // The same rows on lines in memory. The gap to benchmarkAnonymizeLogFile is file and gzip handling.
    void benchmarkAnonymizeText_data()
    {
        benchmarkAnonymizeLogFile_data();
    }

    void benchmarkAnonymizeText()
    {
        QFETCH(int, seedLevel);
        const auto logLines = benchmarkLogContent();
        Anonymizer anonymizer;
        seedForBenchmark(anonymizer, static_cast<SeedLevel>(seedLevel));

        qsizetype anonymizedLength = 0;
        QBENCHMARK {
            for (const auto &logLine : logLines) {
                anonymizedLength += anonymizer.anonymizeText(logLine).size();
            }
        }
        QVERIFY(anonymizedLength > 0);
    }

    // Manual check, skipped unless the size is set, for example:
    // NEXTCLOUD_TEST_LARGE_LOG_MB=500 DebugArchiveAnonymizerTest testLargeLogThroughput
    // It needs about three times that size in free temporary disk space.
    void testLargeLogThroughput_data()
    {
        QTest::addColumn<bool>("gzip");
        QTest::newRow("plain log") << false;
        QTest::newRow("gzip log") << true;
    }

    void testLargeLogThroughput()
    {
        QFETCH(bool, gzip);
        auto sizeIsValid = false;
        const auto targetMegabytes = qEnvironmentVariableIntValue("NEXTCLOUD_TEST_LARGE_LOG_MB", &sizeIsValid);
        if (!sizeIsValid || targetMegabytes <= 0) {
            QSKIP("Set NEXTCLOUD_TEST_LARGE_LOG_MB to the log size in megabytes to run this.");
        }

        QTemporaryDir temporaryDir;
        QVERIFY(temporaryDir.isValid());
        const auto plainPath = temporaryDir.filePath(u"nextcloud.log"_s);
        const auto sourcePath = gzip ? plainPath + u".gz"_s : plainPath;
        const auto destinationPath = temporaryDir.filePath(u"out.log"_s);
        QVERIFY(writeLargeLog(plainPath, targetMegabytes * bytesPerMegabyte));
        const auto sourceBytes = QFileInfo(plainPath).size();
        if (gzip) {
            QVERIFY(compressFile(plainPath, sourcePath));
            QVERIFY(QFile::remove(plainPath));
        }

        Anonymizer anonymizer;
        seedForBenchmark(anonymizer, SeedLevel::ManyNames, largeLogNameCount);

        QElapsedTimer timer;
        timer.start();
        QVERIFY(DebugArchiveAnonymizer::anonymizeLogFile(anonymizer, sourcePath, destinationPath));
        const auto elapsedSeconds = static_cast<double>(timer.elapsed()) / 1000.0;

        qInfo().noquote() << u"%1: %2 MB of log in %3 s, %4 MB/s, peak memory %5 MB (-1 means unknown)"_s.arg(QString::fromUtf8(QTest::currentDataTag()))
                                 .arg(sourceBytes / bytesPerMegabyte)
                                 .arg(elapsedSeconds, 0, 'f', 1)
                                 .arg(static_cast<double>(sourceBytes) / bytesPerMegabyte / elapsedSeconds, 0, 'f', 1)
                                 .arg(peakResidentMegabytes());

        // The start of the output must not hold the seeded values any more.
        QFile outputFile(destinationPath);
        QVERIFY(outputFile.open(QIODevice::ReadOnly));
        const auto outputStart = outputFile.read(largeLogCheckedBytes);
        QVERIFY(!outputStart.isEmpty());
        QVERIFY(!outputStart.contains("report-"));
        QVERIFY(!outputStart.contains("cloud.example.com"));
        QVERIFY(!outputStart.contains("192.168."));
    }

private:
    QTemporaryDir _benchmarkJournalDirectory;
    std::unique_ptr<SyncJournalDb> _benchmarkJournal;
};

QTEST_GUILESS_MAIN(TestDebugArchiveAnonymizer)
#include "testdebugarchiveanonymizer.moc"
