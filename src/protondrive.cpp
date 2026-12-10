// kio_protondrive — browse Proton Drive from Dolphin (protondrive:/) through the official
// `proton-drive` CLI. Every operation shells out to the CLI with --json; listings are cached
// in the worker so navigation doesn't pay the CLI's network round-trip twice.
//
// URL layout:
//   protondrive:/                       sections
//   protondrive:/my-files/a/b           My files
//   protondrive:/devices/<pc>/...       Computers backed up by the desktop app
//   protondrive:/shared-with-me/...     Shared with me
//   protondrive:/shared-by-me/...       Items you've shared
//   protondrive:/trash/<name>           Trash (flat; delete here is permanent)
//
// Nodes are addressed in CLI commands as /my-files/<nodeUid>[/<name>...]: the CLI resolves
// a UID segment directly instead of walking the tree by name, which is one call instead of N.

#include <KConfigGroup>
#include <KIO/WorkerBase>
#include <KSharedConfig>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <algorithm>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeDatabase>
#include <QProcess>
#include <QRandomGenerator>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>

#include <functional>
#include <optional>
#include <sys/stat.h>

using namespace Qt::StringLiterals;

class KIOPluginForMetaData : public QObject
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.kde.kio.worker.protondrive" FILE "protondrive.json")
};

namespace
{

constexpr qint64 kStatMaxAgeMs = 30 * 1000; // stat() may answer from a listing this old
constexpr qint64 kListMaxAgeMs = 2 * 1000; // listDir() right after stat() reuses the fetch
constexpr qint64 kWriteMaxAgeMs = 15 * 1000; // existence checks before writes
constexpr int kMetaTimeoutMs = 180 * 1000;
const QChar kSlashStandIn(0x2215); // "∕" — names containing '/' can't be URL segments

struct Section {
    QString id;
    QString label;
    QString icon;
    bool writableRoot;
};

const QList<Section> &sections()
{
    static const QList<Section> s = {
        {u"my-files"_s, u"My files"_s, u"folder-cloud"_s, true},
        {u"devices"_s, u"Computers"_s, u"computer"_s, false},
        {u"shared-with-me"_s, u"Shared with me"_s, u"folder-publicshare"_s, false},
        {u"shared-by-me"_s, u"Shared by me"_s, u"emblem-shared"_s, false},
        {u"trash"_s, u"Trash"_s, u"user-trash"_s, false},
    };
    return s;
}

const Section *findSection(const QString &id)
{
    for (const auto &s : sections()) {
        if (s.id == id) {
            return &s;
        }
    }
    return nullptr;
}

struct Item {
    QString name; // UDS name (unique within its folder)
    QString cliName; // real name as the CLI knows it
    QString uid; // node UID (device: root folder UID); empty if unknown
    bool isDir = false;
    qint64 size = -1;
    qint64 mtime = 0;
    qint64 ctime = 0;
    QString mime;
    QString icon;
    bool shared = false;
    bool ambiguous = false; // trash entry whose name is not unique
};

struct Listing {
    QList<Item> items;
    QElapsedTimer age;
};

struct CliResult {
    bool ok = false;
    bool killed = false;
    QByteArray out;
    QString error;
};

QString keyOf(const QStringList &segs)
{
    return u"/"_s + segs.join(u'/');
}

QString toCliName(QString s)
{
    return s.replace(kSlashStandIn, u'/');
}

/** Escape a name as a single CLI path segment. */
QString esc(const QString &name)
{
    QString n = name;
    return n.replace(u'/', u"\\/"_s);
}

qint64 parseTime(const QJsonValue &v)
{
    if (!v.isString()) {
        return 0;
    }
    const auto dt = QDateTime::fromString(v.toString(), Qt::ISODateWithMs);
    return dt.isValid() ? dt.toSecsSinceEpoch() : 0;
}

QString resultString(const QJsonValue &v)
{
    const auto o = v.toObject();
    if (o.value(u"ok"_s).toBool()) {
        return o.value(u"value"_s).toString();
    }
    return {};
}

QString guessMime(const QString &name, const QString &mediaType)
{
    static QMimeDatabase db;
    const auto byName = db.mimeTypeForFile(name, QMimeDatabase::MatchExtension);
    if (!byName.isDefault()) {
        return byName.name();
    }
    if (!mediaType.isEmpty()) {
        return mediaType;
    }
    return u"application/octet-stream"_s;
}

Item itemFromNode(const QJsonObject &n)
{
    Item it;
    it.uid = n.value(u"uid"_s).toString();
    it.cliName = resultString(n.value(u"name"_s));
    if (it.cliName.isEmpty()) {
        it.cliName = it.uid; // the CLI falls back to the UID for undecryptable names too
    }
    it.name = QString(it.cliName).replace(u'/', kSlashStandIn);
    const auto type = n.value(u"type"_s).toString();
    it.isDir = (type == u"folder"_s || type == u"album"_s);

    const auto rev = n.value(u"activeRevision"_s).toObject();
    if (!it.isDir) {
        if (rev.contains(u"claimedSize"_s)) {
            it.size = qint64(rev.value(u"claimedSize"_s).toDouble());
        } else if (rev.contains(u"storageSize"_s)) {
            it.size = qint64(rev.value(u"storageSize"_s).toDouble());
        }
    }
    it.mtime = parseTime(rev.value(u"claimedModificationTime"_s));
    if (!it.mtime) {
        it.mtime = parseTime(n.value(u"folder"_s).toObject().value(u"claimedModificationTime"_s));
    }
    if (!it.mtime) {
        it.mtime = parseTime(n.value(u"modificationTime"_s));
    }
    it.ctime = parseTime(n.value(u"creationTime"_s));
    it.shared = n.value(u"isShared"_s).toBool();
    it.mime = it.isDir ? u"inode/directory"_s : guessMime(it.cliName, n.value(u"mediaType"_s).toString());
    return it;
}

Item itemFromDevice(const QJsonObject &d)
{
    Item it;
    auto nameObj = d.value(u"name"_s).toObject();
    it.cliName = nameObj.value(u"ok"_s).toBool() ? nameObj.value(u"value"_s).toString()
                                                 : nameObj.value(u"error"_s).toObject().value(u"name"_s).toString();
    if (it.cliName.isEmpty()) {
        it.cliName = u"Device"_s;
    }
    it.name = QString(it.cliName).replace(u'/', kSlashStandIn);
    it.uid = d.value(u"rootFolderUid"_s).toString();
    it.isDir = true;
    it.mime = u"inode/directory"_s;
    it.icon = u"computer"_s;
    it.mtime = parseTime(d.value(u"lastSyncTime"_s));
    if (!it.mtime) {
        it.mtime = parseTime(d.value(u"creationTime"_s));
    }
    return it;
}

/** Pull the useful line out of the CLI's stderr. */
QString extractError(const QByteArray &stderrData, const QByteArray &stdoutData)
{
    QString text = QString::fromUtf8(stderrData).trimmed();
    if (text.isEmpty()) {
        text = QString::fromUtf8(stdoutData).trimmed();
    }
    const auto lines = text.split(u'\n', Qt::SkipEmptyParts);
    for (const auto &raw : lines) {
        const auto l = raw.trimmed();
        if (l.startsWith(u"Trace: "_s)) {
            return l.mid(7);
        }
    }
    for (const auto &raw : lines) {
        const auto l = raw.trimmed();
        if (l.isEmpty() || l.startsWith(u"==="_s) || l.startsWith(u"at "_s)) {
            continue;
        }
        return l;
    }
    return text.isEmpty() ? u"The proton-drive command failed"_s : text;
}

qint64 dirSize(const QString &path)
{
    qint64 total = 0;
    QDirIterator it(path, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
    }
    return total;
}

// ---- access ----------------------------------------------------------------------------
// Proton Drive is read only by default. Right-click → Proton Drive → Enable Writing… opens a
// dialog (protondrive-access) that grants, for at most an hour, one of two levels:
//   ~/.config/kio-protondrive/unlocked-until   adding allowed until this Unix time
//                                              (upload new files, create folders, copy)
//   ~/.config/kio-protondrive/full-until       also delete, move, rename, replace, until this time
// Every write is checked against these files at the moment it happens.

QString configDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + u"/kio-protondrive"_s;
}

qint64 readEpoch(const QString &name)
{
    QFile f(configDir() + u"/"_s + name);
    if (!f.open(QIODevice::ReadOnly)) {
        return 0;
    }
    bool ok = false;
    const qint64 t = QString::fromUtf8(f.readAll()).trimmed().toLongLong(&ok);
    return ok ? t : 0;
}

void writeEpoch(const QString &name, qint64 t)
{
    QDir().mkpath(configDir());
    QFile f(configDir() + u"/"_s + name);
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        f.write(QByteArray::number(t));
    }
}

qint64 now()
{
    return QDateTime::currentSecsSinceEpoch();
}

qint64 unlockedUntil()
{
    return readEpoch(u"unlocked-until"_s);
}

bool isUnlocked()
{
    return now() < unlockedUntil();
}

qint64 fullUntil()
{
    return std::min(readEpoch(u"full-until"_s), unlockedUntil());
}

bool isFull()
{
    return now() < fullUntil();
}

enum class Level { Add, Full };

QString hhmm(qint64 t)
{
    return QDateTime::fromSecsSinceEpoch(t).toString(u"HH:mm"_s);
}

// ---- settings (shown as entries under protondrive:/settings) ------------------------------

const QString kSettingsSeg = u"settings"_s;
const QString kChangeAccessSeg = u"change-access"_s;

struct Choice {
    int value;
    QString label;
};

struct SettingDef {
    QString id;
    QString title;
    QString icon;
    int def;
    QList<Choice> choices;
};

const QList<SettingDef> &settingDefs()
{
    static const QList<SettingDef> defs = {
        {u"status-message"_s, u"Status bar message"_s, u"dialog-information"_s, 1, {{1, u"On"_s}, {0, u"Off"_s}}},
    };
    return defs;
}

const SettingDef *findSetting(const QString &id)
{
    for (const auto &d : settingDefs()) {
        if (d.id == id) {
            return &d;
        }
    }
    return nullptr;
}

QSettings settingsStore()
{
    return QSettings(configDir() + u"/settings.ini"_s, QSettings::IniFormat);
}

int settingValue(const SettingDef &d)
{
    const int v = settingsStore().value(d.id, d.def).toInt();
    for (const auto &c : d.choices) {
        if (c.value == v) {
            return v;
        }
    }
    return d.def;
}

int settingValue(const QString &id)
{
    const auto *d = findSetting(id);
    return d ? settingValue(*d) : 0;
}

QString choiceLabel(const SettingDef &d, int v)
{
    for (const auto &c : d.choices) {
        if (c.value == v) {
            return c.label;
        }
    }
    return QString::number(v);
}

KIO::UDSEntry dirEntry(const QString &name, const QString &display, const QString &icon)
{
    KIO::UDSEntry e;
    e.fastInsert(KIO::UDSEntry::UDS_NAME, name);
    e.fastInsert(KIO::UDSEntry::UDS_DISPLAY_NAME, display);
    e.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, S_IFDIR);
    e.fastInsert(KIO::UDSEntry::UDS_ACCESS, 0500);
    e.fastInsert(KIO::UDSEntry::UDS_MIME_TYPE, u"inode/directory"_s);
    e.fastInsert(KIO::UDSEntry::UDS_ICON_NAME, icon);
    return e;
}

QString accessSummary()
{
    if (isFull()) {
        return u"Full access until %1"_s.arg(hhmm(fullUntil()));
    }
    if (isUnlocked()) {
        return u"Adding only until %1"_s.arg(hhmm(unlockedUntil()));
    }
    return u"Read only"_s;
}

} // namespace

class ProtonDriveWorker : public KIO::WorkerBase
{
public:
    ProtonDriveWorker(const QByteArray &pool, const QByteArray &app)
        : KIO::WorkerBase("protondrive", pool, app)
    {
    }

    KIO::WorkerResult listDir(const QUrl &url) override;
    KIO::WorkerResult stat(const QUrl &url) override;
    KIO::WorkerResult mimetype(const QUrl &url) override;
    KIO::WorkerResult get(const QUrl &url) override;
    KIO::WorkerResult put(const QUrl &url, int permissions, KIO::JobFlags flags) override;
    KIO::WorkerResult mkdir(const QUrl &url, int permissions) override;
    KIO::WorkerResult rename(const QUrl &src, const QUrl &dest, KIO::JobFlags flags) override;
    KIO::WorkerResult copy(const QUrl &src, const QUrl &dest, int permissions, KIO::JobFlags flags) override;
    KIO::WorkerResult del(const QUrl &url, bool isfile) override;

private:
    QHash<QString, Listing> m_lists;
    QString m_cli;
    bool m_locked = true; // refreshed at the start of listDir/stat; only cosmetic (access bits)

    std::optional<KIO::WorkerResult> requireAccess(Level level, const QUrl &url, const QUrl &other = {});
    std::optional<KIO::WorkerResult> refuseMoveFallback(const QUrl &dest, const QUrl &src = {});
    void warnNotDone(const QString &text);
    bool isViewListing() const;
    KIO::WorkerResult listSettings(const QUrl &url, const QStringList &segs);
    KIO::WorkerResult statSettings(const QUrl &url, const QStringList &segs);

    // --- CLI
    QString cliPath();
    CliResult run(const QStringList &args, int timeoutMs = kMetaTimeoutMs, const std::function<void()> &tick = {});
    KIO::WorkerResult failFrom(const CliResult &r, const QUrl &url);
    KIO::WorkerResult checkItemResults(const CliResult &r, const QUrl &url);

    // --- paths & cache
    static QStringList segments(const QUrl &url);
    std::optional<KIO::WorkerResult> fetchListing(const QStringList &segs, qint64 maxAgeMs);
    const Item *cachedItem(const QStringList &segs) const;
    std::optional<KIO::WorkerResult> lookupItem(const QStringList &segs, qint64 maxAgeMs, const Item **out);
    std::optional<KIO::WorkerResult> resolve(const QStringList &segs, QString *cli);
    void forget(const QStringList &folderSegs);
    void upsert(const QStringList &folderSegs, const Item &item);
    std::optional<KIO::WorkerResult> checkWritableFolder(const QStringList &folderSegs, const QUrl &url);
    std::optional<KIO::WorkerResult> clearDestination(const QStringList &destSegs, const QUrl &dest, KIO::JobFlags flags);

    // --- entries
    KIO::UDSEntry entryFor(const Item &it, bool readOnly) const;
    KIO::UDSEntry rootEntry() const;
    KIO::UDSEntry sectionEntry(const Section &s) const;
};

// ===================================================================== CLI

QString ProtonDriveWorker::cliPath()
{
    if (!m_cli.isEmpty()) {
        return m_cli;
    }
    const auto env = qEnvironmentVariable("PROTON_DRIVE_CLI");
    if (!env.isEmpty() && QFileInfo(env).isExecutable()) {
        return m_cli = env;
    }
    m_cli = QStandardPaths::findExecutable(u"proton-drive"_s);
    if (m_cli.isEmpty()) {
        const auto home = QDir::homePath();
        m_cli = QStandardPaths::findExecutable(u"proton-drive"_s,
                                               {home + u"/.local/bin"_s, home + u"/bin"_s, u"/usr/local/bin"_s, u"/opt/proton-drive"_s});
    }
    return m_cli;
}

CliResult ProtonDriveWorker::run(const QStringList &args, int timeoutMs, const std::function<void()> &tick)
{
    CliResult res;
    const auto cli = cliPath();
    if (cli.isEmpty()) {
        res.error = u"The proton-drive CLI was not found. Install it from proton.me/download/drive/cli and put it on your PATH or in ~/.local/bin."_s;
        return res;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        QProcess p;
        p.setProgram(cli);
        p.setArguments(args + QStringList{u"--json"_s});
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(u"NO_COLOR"_s, u"1"_s);
        p.setProcessEnvironment(env);
        p.start();
        if (!p.waitForStarted(10000)) {
            res.error = p.errorString();
            return res;
        }
        QElapsedTimer timer;
        timer.start();
        while (!p.waitForFinished(200)) {
            if (wasKilled()) {
                p.kill();
                p.waitForFinished(2000);
                res.killed = true;
                return res;
            }
            if (timeoutMs > 0 && timer.elapsed() > timeoutMs) {
                p.kill();
                p.waitForFinished(2000);
                res.error = u"The proton-drive command timed out"_s;
                return res;
            }
            if (tick) {
                tick();
            }
        }
        res.out = p.readAllStandardOutput();
        const auto err = p.readAllStandardError();
        res.ok = (p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0);
        if (res.ok) {
            return res;
        }
        res.error = extractError(err, res.out);
        // Several workers can run the CLI at once; retry a transient cache-lock clash once.
        if (!res.error.contains(u"locked"_s, Qt::CaseInsensitive) && !res.error.contains(u"SQLITE_BUSY"_s)) {
            return res;
        }
    }
    return res;
}

KIO::WorkerResult ProtonDriveWorker::failFrom(const CliResult &r, const QUrl &url)
{
    if (r.killed) {
        return KIO::WorkerResult::fail(KIO::ERR_USER_CANCELED, url.toDisplayString());
    }
    const auto &e = r.error;
    if (e.contains(u"login first"_s, Qt::CaseInsensitive)) {
        return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED,
                                       u"You're not signed in to Proton Drive.\nRun \"proton-drive auth login\" in a terminal to sign in."_s);
    }
    if (e.contains(u"not found"_s, Qt::CaseInsensitive)) {
        return KIO::WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, url.toDisplayString());
    }
    if (e.contains(u"already exists"_s, Qt::CaseInsensitive)) {
        return KIO::WorkerResult::fail(KIO::ERR_FILE_ALREADY_EXIST, url.toDisplayString());
    }
    if (e.contains(u"quota"_s, Qt::CaseInsensitive) || (e.contains(u"storage"_s, Qt::CaseInsensitive) && e.contains(u"full"_s, Qt::CaseInsensitive))) {
        return KIO::WorkerResult::fail(KIO::ERR_DISK_FULL, url.toDisplayString());
    }
    return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED, e);
}

/** trash/move/copy/delete exit 0 even when individual items fail; check each result. */
KIO::WorkerResult ProtonDriveWorker::checkItemResults(const CliResult &r, const QUrl &url)
{
    if (!r.ok) {
        return failFrom(r, url);
    }
    const auto doc = QJsonDocument::fromJson(r.out);
    for (const auto &v : doc.array()) {
        const auto o = v.toObject();
        if (o.contains(u"ok"_s) && !o.value(u"ok"_s).toBool()) {
            CliResult fake;
            fake.error = o.value(u"error"_s).toObject().value(u"message"_s).toString();
            if (fake.error.isEmpty()) {
                fake.error = u"Proton Drive refused the operation"_s;
            }
            return failFrom(fake, url);
        }
    }
    return KIO::WorkerResult::pass();
}

// ===================================================================== paths & cache

QStringList ProtonDriveWorker::segments(const QUrl &url)
{
    return url.path(QUrl::FullyDecoded).split(u'/', Qt::SkipEmptyParts);
}

const Item *ProtonDriveWorker::cachedItem(const QStringList &segs) const
{
    if (segs.size() < 2) {
        return nullptr;
    }
    const auto it = m_lists.constFind(keyOf(segs.mid(0, segs.size() - 1)));
    if (it == m_lists.constEnd()) {
        return nullptr;
    }
    for (const auto &item : it->items) {
        if (item.name == segs.last()) {
            return &item;
        }
    }
    return nullptr;
}

/** Build the CLI path for a URL (segments below the root). */
std::optional<KIO::WorkerResult> ProtonDriveWorker::resolve(const QStringList &segs, QString *cli)
{
    const QUrl url(u"protondrive:"_s + keyOf(segs));
    if (segs.isEmpty()) {
        *cli = u"/"_s;
        return std::nullopt;
    }
    const auto *sec = findSection(segs[0]);
    if (!sec) {
        return KIO::WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, url.toDisplayString());
    }
    if (segs.size() == 1) {
        *cli = u"/"_s + sec->id;
        return std::nullopt;
    }

    if (sec->id == u"trash"_s) {
        if (segs.size() > 2) {
            return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED, u"Proton Drive can't browse inside trashed folders. Restore the folder first."_s);
        }
        const Item *item = nullptr;
        if (auto err = lookupItem(segs, kStatMaxAgeMs, &item)) {
            return err;
        }
        if (item->ambiguous) {
            return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED,
                                           u"Several trashed items are called \"%1\". The Proton Drive CLI can only address trash items by name, so restore or delete this one from the Proton Drive web app."_s
                                               .arg(item->cliName));
        }
        *cli = u"/trash/"_s + esc(item->cliName);
        return std::nullopt;
    }

    // Deepest cached ancestor-or-self with a known UID.
    for (int k = segs.size(); k >= 2; --k) {
        const Item *item = cachedItem(segs.mid(0, k));
        if (item && !item->uid.isEmpty()) {
            QString path = u"/my-files/"_s + item->uid;
            for (int i = k; i < segs.size(); ++i) {
                path += u"/"_s + esc(toCliName(segs[i]));
            }
            *cli = path;
            return std::nullopt;
        }
    }

    // Nothing cached. Name paths work for every section except shared-by-me.
    if (sec->id == u"shared-by-me"_s) {
        const Item *item = nullptr;
        if (auto err = lookupItem(segs.mid(0, 2), kStatMaxAgeMs, &item)) {
            return err;
        }
        QString path = u"/my-files/"_s + item->uid;
        for (int i = 2; i < segs.size(); ++i) {
            path += u"/"_s + esc(toCliName(segs[i]));
        }
        *cli = path;
        return std::nullopt;
    }
    QString path = u"/"_s + sec->id;
    for (int i = 1; i < segs.size(); ++i) {
        path += u"/"_s + esc(toCliName(segs[i]));
    }
    *cli = path;
    return std::nullopt;
}

std::optional<KIO::WorkerResult> ProtonDriveWorker::fetchListing(const QStringList &segs, qint64 maxAgeMs)
{
    const auto key = keyOf(segs);
    const auto cached = m_lists.constFind(key);
    if (cached != m_lists.constEnd() && cached->age.isValid() && cached->age.elapsed() <= maxAgeMs) {
        return std::nullopt;
    }

    const QUrl url(u"protondrive:"_s + key);
    QString cli;
    if (auto err = resolve(segs, &cli)) {
        return err;
    }
    if (const Item *self = cachedItem(segs); self && !self->isDir) {
        return KIO::WorkerResult::fail(KIO::ERR_IS_FILE, url.toDisplayString());
    }

    const auto r = run({u"filesystem"_s, u"list"_s, cli});
    if (!r.ok) {
        return failFrom(r, url);
    }
    const auto arr = QJsonDocument::fromJson(r.out).array();
    const bool deviceRoot = segs.size() == 1 && segs[0] == u"devices"_s;
    const bool trash = segs.size() == 1 && segs[0] == u"trash"_s;

    Listing listing;
    QHash<QString, int> nameCount;
    for (const auto &v : arr) {
        const auto o = v.toObject();
        Item item = deviceRoot ? itemFromDevice(o) : itemFromNode(o);
        if (!deviceRoot && segs[0] != u"my-files"_s && !trash && o.value(u"type"_s).toString() != u"file"_s
            && o.value(u"type"_s).toString() != u"folder"_s) {
            continue; // skip photos/albums that leak into shared listings
        }
        nameCount[item.name]++;
        listing.items.append(item);
    }
    // UDS names must be unique within a folder; disambiguate duplicates (common in trash).
    QHash<QString, int> seen;
    for (auto &item : listing.items) {
        if (nameCount.value(item.name) > 1) {
            const int n = ++seen[item.name];
            item.ambiguous = trash;
            if (n > 1) {
                QFileInfo fi(item.name);
                const auto suffix = fi.completeSuffix();
                const auto base = item.isDir || suffix.isEmpty() ? item.name : item.name.left(item.name.size() - suffix.size() - 1);
                item.name = item.isDir || suffix.isEmpty() ? u"%1 (%2)"_s.arg(base).arg(n) : u"%1 (%2).%3"_s.arg(base).arg(n).arg(suffix);
            }
        }
    }
    listing.age.start();
    m_lists.insert(key, listing);
    return std::nullopt;
}

std::optional<KIO::WorkerResult> ProtonDriveWorker::lookupItem(const QStringList &segs, qint64 maxAgeMs, const Item **out)
{
    const QUrl url(u"protondrive:"_s + keyOf(segs));
    const auto parent = segs.mid(0, segs.size() - 1);
    if (auto err = fetchListing(parent, maxAgeMs)) {
        return err;
    }
    *out = cachedItem(segs);
    if (!*out) {
        // Maybe the listing is just stale; refetch once if it isn't brand new.
        const auto &l = m_lists[keyOf(parent)];
        if (l.age.elapsed() > 3000) {
            if (auto err = fetchListing(parent, 0)) {
                return err;
            }
            *out = cachedItem(segs);
        }
    }
    if (!*out) {
        return KIO::WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, url.toDisplayString());
    }
    return std::nullopt;
}

void ProtonDriveWorker::forget(const QStringList &folderSegs)
{
    m_lists.remove(keyOf(folderSegs));
}

void ProtonDriveWorker::upsert(const QStringList &folderSegs, const Item &item)
{
    auto it = m_lists.find(keyOf(folderSegs));
    if (it == m_lists.end()) {
        return;
    }
    for (auto &existing : it->items) {
        if (existing.name == item.name) {
            const auto uid = existing.uid;
            existing = item;
            if (existing.uid.isEmpty()) {
                existing.uid = uid; // a new revision keeps the node
            }
            return;
        }
    }
    it->items.append(item);
}

std::optional<KIO::WorkerResult> ProtonDriveWorker::checkWritableFolder(const QStringList &folderSegs, const QUrl &url)
{
    if (folderSegs.isEmpty()) {
        return KIO::WorkerResult::fail(KIO::ERR_WRITE_ACCESS_DENIED, url.toDisplayString());
    }
    const auto *sec = findSection(folderSegs[0]);
    if (!sec) {
        return KIO::WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, url.toDisplayString());
    }
    if (sec->id == u"trash"_s || (folderSegs.size() == 1 && !sec->writableRoot)) {
        return KIO::WorkerResult::fail(KIO::ERR_WRITE_ACCESS_DENIED, url.toDisplayString());
    }
    return std::nullopt;
}

/** If dest exists: fail unless Overwrite, in which case trash the existing node. */
std::optional<KIO::WorkerResult> ProtonDriveWorker::clearDestination(const QStringList &destSegs, const QUrl &dest, KIO::JobFlags flags)
{
    const auto parent = destSegs.mid(0, destSegs.size() - 1);
    if (auto err = fetchListing(parent, kWriteMaxAgeMs)) {
        return err;
    }
    const Item *existing = cachedItem(destSegs);
    if (!existing) {
        return std::nullopt;
    }
    if (!(flags & KIO::Overwrite)) {
        return KIO::WorkerResult::fail(existing->isDir ? KIO::ERR_DIR_ALREADY_EXIST : KIO::ERR_FILE_ALREADY_EXIST, dest.toDisplayString());
    }
    if (auto locked = requireAccess(Level::Full, dest)) { // replacing means trashing what's there
        return locked;
    }
    QString cli;
    if (auto err = resolve(destSegs, &cli)) {
        return err;
    }
    const auto r = run({u"filesystem"_s, u"trash"_s, cli});
    if (auto res = checkItemResults(r, dest); !res.success()) {
        return res;
    }
    forget(parent);
    forget({u"trash"_s});
    return std::nullopt;
}

// ===================================================================== access

bool ProtonDriveWorker::isViewListing() const
{
    // A folder shown in a window (Dolphin, file dialogs) — not a copy job's recursive
    // sub-listing, and not a script without a window.
    return hasMetaData(u"window-id"_s) && !hasMetaData(u"no-auth-prompt"_s);
}

QString cacheDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + u"/kio-protondrive"_s;
}

/** A popup that can't be missed: Dolphin may show a worker error only in its status bar, or a
 *  multi-file job may skip it. KIO puts a "Do not show again" box on every worker popup and would
 *  replay a ticked answer silently; a one-time key means it can never be silenced. */
void ProtonDriveWorker::warnNotDone(const QString &text)
{
    // One popup per burst (e.g. a 200-file delete fails 200 times).
    const QString stamp = cacheDir() + u"/last-warning"_s;
    QDir().mkpath(cacheDir());
    const auto last = QFileInfo(stamp).lastModified();
    if (last.isValid() && last.secsTo(QDateTime::currentDateTime()) < 10) {
        return;
    }
    QFile touch(stamp);
    if (touch.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        touch.write("1");
        touch.close();
    }
    {
        auto cfg = KSharedConfig::openConfig(u"kioslaverc"_s, KConfig::SimpleConfig);
        KConfigGroup cg = cfg->group(u"Notification Messages"_s);
        bool changed = false;
        for (const auto &key : cg.keyList()) {
            if (key.startsWith(u"protondrive-"_s)) {
                cg.deleteEntry(key);
                changed = true;
            }
        }
        if (changed) {
            cfg->sync();
        }
    }
    const QString onceKey = u"protondrive-warning-%1-%2"_s.arg(now()).arg(QRandomGenerator::global()->generate());
    messageBox(text, Information, u"Proton Drive: not done"_s, QString(), QString(), onceKey);
}

std::optional<KIO::WorkerResult> ProtonDriveWorker::requireAccess(Level level, const QUrl &url, const QUrl &other)
{
    for (const auto &u : {url, other}) {
        if (!u.isEmpty() && segments(u).value(0) == kSettingsSeg) {
            return KIO::WorkerResult::fail(KIO::ERR_ACCESS_DENIED, u.toDisplayString());
        }
    }
    if (isFull() || (level == Level::Add && isUnlocked())) {
        return std::nullopt;
    }
    const QString name = url.fileName().isEmpty() ? url.toDisplayString() : url.fileName();
    QString text;
    if (isUnlocked()) {
        text = u"Nothing was changed in your Proton Drive (“%1”).\n\n"
               u"Writing is on in adding-only mode: you can upload new files, create folders and copy, "
               u"but not delete, move, rename or replace anything.\n\n"
               u"To do this, right-click → Proton Drive → Enable Writing… and tick "
               u"“Also allow deleting, moving, renaming and replacing files”."_s.arg(name);
    } else {
        text = u"Nothing was changed in your Proton Drive (“%1”).\n\n"
               u"Proton Drive is read only.\n\n"
               u"To make changes, right-click → Proton Drive → Enable Writing…"_s.arg(name);
    }
    warnNotDone(text);
    return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED, text);
}

// When a move is refused, KIO may fall back to "copy, then delete the original". In adding-only
// mode the copy would succeed and the delete fail: a duplicate where the user expected a move.
// So a refused move also refuses, for two minutes, anything written at or under its destination.
const QString kRefusedMoves = u"/refused-moves"_s;

std::optional<KIO::WorkerResult> ProtonDriveWorker::refuseMoveFallback(const QUrl &dest, const QUrl &src)
{
    QFile f(cacheDir() + kRefusedMoves);
    if (!f.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    const auto d = dest.adjusted(QUrl::StripTrailingSlash).toString();
    const auto sStr = src.adjusted(QUrl::StripTrailingSlash).toString();
    const auto under = [](const QString &path, const QString &root) {
        return !path.isEmpty() && (path == root || path.startsWith(root + u'/'));
    };
    for (const auto &line : QString::fromUtf8(f.readAll()).split(u'\n', Qt::SkipEmptyParts)) {
        const auto parts = line.split(u'\t');
        if (parts.size() != 3 || now() - parts[0].toLongLong() > 120) {
            continue;
        }
        if (under(d, parts[1]) || under(sStr, parts[2])) {
            return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED,
                                           u"Not copied: this is part of a move that adding-only mode doesn't allow."_s);
        }
    }
    return std::nullopt;
}

KIO::WorkerResult ProtonDriveWorker::statSettings(const QUrl &url, const QStringList &segs)
{
    if (segs.size() == 1) {
        statEntry(dirEntry(kSettingsSeg, u"Settings"_s, u"configure"_s));
        return KIO::WorkerResult::pass();
    }
    if (segs.size() == 2 && segs[1] == kChangeAccessSeg) {
        statEntry(dirEntry(kChangeAccessSeg, u"Current access"_s, u"object-unlocked"_s));
        return KIO::WorkerResult::pass();
    }
    const auto *d = findSetting(segs.value(1));
    if (!d || segs.size() > 3) {
        return KIO::WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, url.toDisplayString());
    }
    statEntry(dirEntry(segs.last(), segs.size() == 2 ? d->title : segs.last(), d->icon));
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::listSettings(const QUrl &url, const QStringList &segs)
{
    const QUrl settingsUrl(u"protondrive:/settings"_s);
    if (segs.size() == 1) {
        KIO::UDSEntryList list;
        list.append(dirEntry(kChangeAccessSeg,
                             isUnlocked() ? u"Current access: %1 — open to make read only"_s.arg(accessSummary())
                                          : u"Current access: Read only (right-click → Proton Drive → Enable Writing…)"_s,
                             isUnlocked() ? u"object-unlocked"_s : u"object-locked"_s));
        for (const auto &d : settingDefs()) {
            list.append(dirEntry(d.id, u"%1: %2"_s.arg(d.title, choiceLabel(d, settingValue(d))), d.icon));
        }
        listEntries(list);
        return KIO::WorkerResult::pass();
    }

    // Everything below acts on click. Never act for copy jobs or scripts.
    if (segs.size() == 2 && segs[1] == kChangeAccessSeg) {
        if (isViewListing()) {
            writeEpoch(u"full-until"_s, 0);
            writeEpoch(u"unlocked-until"_s, 0);
            redirection(QUrl(u"protondrive:/settings"_s));
        }
        return KIO::WorkerResult::pass();
    }
    const auto *d = findSetting(segs.value(1));
    if (!d || segs.size() > 3) {
        return KIO::WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, url.toDisplayString());
    }
    if (segs.size() == 2) {
        const int current = settingValue(*d);
        KIO::UDSEntryList list;
        for (const auto &c : d->choices) {
            const bool on = c.value == current;
            list.append(dirEntry(QString::number(c.value),
                                 on ? u"✓ %1 (current)"_s.arg(c.label) : c.label,
                                 on ? u"dialog-ok-apply"_s : u"go-next"_s));
        }
        listEntries(list);
        return KIO::WorkerResult::pass();
    }
    // segs.size() == 3: pick a value
    if (isViewListing()) {
        bool ok = false;
        const int v = segs[2].toInt(&ok);
        for (const auto &c : d->choices) {
            if (ok && c.value == v) {
                auto st = settingsStore();
                st.setValue(d->id, v);
                st.sync();
            }
        }
        redirection(settingsUrl);
    }
    return KIO::WorkerResult::pass();
}

// ===================================================================== entries

KIO::UDSEntry ProtonDriveWorker::entryFor(const Item &it, bool readOnly) const
{
    KIO::UDSEntry e;
    e.reserve(10);
    e.fastInsert(KIO::UDSEntry::UDS_NAME, it.name);
    e.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, it.isDir ? S_IFDIR : S_IFREG);
    readOnly = readOnly || m_locked;
    e.fastInsert(KIO::UDSEntry::UDS_ACCESS, it.isDir ? (readOnly ? 0500 : 0700) : (readOnly ? 0400 : 0600));
    e.fastInsert(KIO::UDSEntry::UDS_MIME_TYPE, it.mime);
    if (it.size >= 0) {
        e.fastInsert(KIO::UDSEntry::UDS_SIZE, it.size);
    }
    if (it.mtime) {
        e.fastInsert(KIO::UDSEntry::UDS_MODIFICATION_TIME, it.mtime);
    }
    if (it.ctime) {
        e.fastInsert(KIO::UDSEntry::UDS_CREATION_TIME, it.ctime);
    }
    if (!it.icon.isEmpty()) {
        e.fastInsert(KIO::UDSEntry::UDS_ICON_NAME, it.icon);
    }
    QStringList overlays;
    if (it.shared) {
        overlays << u"emblem-shared"_s;
    }
    if (m_locked && it.isDir) {
        overlays << u"emblem-readonly"_s;
    }
    if (!overlays.isEmpty()) {
        e.fastInsert(KIO::UDSEntry::UDS_ICON_OVERLAY_NAMES, overlays.join(u','));
    }
    return e;
}

KIO::UDSEntry ProtonDriveWorker::rootEntry() const
{
    KIO::UDSEntry e;
    e.fastInsert(KIO::UDSEntry::UDS_NAME, u"."_s);
    e.fastInsert(KIO::UDSEntry::UDS_DISPLAY_NAME, u"Proton Drive"_s);
    e.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, S_IFDIR);
    e.fastInsert(KIO::UDSEntry::UDS_ACCESS, 0500);
    e.fastInsert(KIO::UDSEntry::UDS_MIME_TYPE, u"inode/directory"_s);
    e.fastInsert(KIO::UDSEntry::UDS_ICON_NAME, u"folder-cloud"_s);
    return e;
}

KIO::UDSEntry ProtonDriveWorker::sectionEntry(const Section &s) const
{
    KIO::UDSEntry e;
    e.fastInsert(KIO::UDSEntry::UDS_NAME, s.id);
    e.fastInsert(KIO::UDSEntry::UDS_DISPLAY_NAME, s.label);
    e.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, S_IFDIR);
    e.fastInsert(KIO::UDSEntry::UDS_ACCESS, s.writableRoot && !m_locked ? 0700 : 0500);
    if (m_locked) {
        e.fastInsert(KIO::UDSEntry::UDS_ICON_OVERLAY_NAMES, u"emblem-readonly"_s);
    }
    e.fastInsert(KIO::UDSEntry::UDS_MIME_TYPE, u"inode/directory"_s);
    e.fastInsert(KIO::UDSEntry::UDS_ICON_NAME, s.icon);
    return e;
}

// ===================================================================== operations

KIO::WorkerResult ProtonDriveWorker::listDir(const QUrl &url)
{
    const auto segs = segments(url);
    if (segs.value(0) == kSettingsSeg) {
        return listSettings(url, segs);
    }
    m_locked = !isUnlocked();
    if (isViewListing() && settingValue(u"status-message"_s)) {
        if (isFull()) {
            infoMessage(u"🔓 Proton Drive: full access (including deleting) until %1"_s.arg(hhmm(fullUntil())));
        } else if (!m_locked) {
            infoMessage(u"➕ Proton Drive: adding only until %1 — nothing can be deleted or replaced"_s.arg(hhmm(unlockedUntil())));
        } else {
            infoMessage(u"🔒 Proton Drive: read only. To add files: right-click → Proton Drive → Enable Writing…"_s);
        }
    }
    if (segs.isEmpty()) {
        KIO::UDSEntryList list;
        for (const auto &s : sections()) {
            list.append(sectionEntry(s));
        }
        list.append(dirEntry(kSettingsSeg, u"Settings"_s, u"configure"_s));
        listEntries(list);
        return KIO::WorkerResult::pass();
    }
    if (auto err = fetchListing(segs, kListMaxAgeMs)) {
        return *err;
    }
    const bool readOnly = segs[0] == u"trash"_s || (segs.size() == 1 && segs[0] == u"devices"_s);
    KIO::UDSEntryList list;
    for (const auto &item : m_lists[keyOf(segs)].items) {
        list.append(entryFor(item, readOnly));
    }
    listEntries(list);
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::stat(const QUrl &url)
{
    m_locked = !isUnlocked();
    const auto segs = segments(url);
    if (segs.value(0) == kSettingsSeg) {
        return statSettings(url, segs);
    }
    if (segs.isEmpty()) {
        statEntry(rootEntry());
        return KIO::WorkerResult::pass();
    }
    if (segs.size() == 1) {
        const auto *sec = findSection(segs[0]);
        if (!sec) {
            return KIO::WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, url.toDisplayString());
        }
        statEntry(sectionEntry(*sec));
        return KIO::WorkerResult::pass();
    }
    const Item *item = nullptr;
    if (auto err = lookupItem(segs, kStatMaxAgeMs, &item)) {
        return *err;
    }
    statEntry(entryFor(*item, segs[0] == u"trash"_s));
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::mimetype(const QUrl &url)
{
    const auto segs = segments(url);
    if (segs.size() < 2) {
        mimeType(u"inode/directory"_s);
        return KIO::WorkerResult::pass();
    }
    const Item *item = nullptr;
    if (auto err = lookupItem(segs, kStatMaxAgeMs, &item)) {
        return *err;
    }
    mimeType(item->mime);
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::get(const QUrl &url)
{
    const auto segs = segments(url);
    if (segs.size() < 2) {
        return KIO::WorkerResult::fail(KIO::ERR_IS_DIRECTORY, url.toDisplayString());
    }
    if (segs[0] == u"trash"_s) {
        return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED, u"Trashed files can't be opened. Restore them first."_s);
    }
    const Item *item = nullptr;
    if (auto err = lookupItem(segs, kStatMaxAgeMs, &item)) {
        return *err;
    }
    if (item->isDir) {
        return KIO::WorkerResult::fail(KIO::ERR_IS_DIRECTORY, url.toDisplayString());
    }
    const Item snapshot = *item;
    QString cli;
    if (auto err = resolve(segs, &cli)) {
        return *err;
    }

    QTemporaryDir tmp(QDir::tempPath() + u"/kio-protondrive-XXXXXX"_s);
    if (!tmp.isValid()) {
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_WRITE, tmp.path());
    }

    if (snapshot.size >= 0) {
        totalSize(snapshot.size);
    }
    mimeType(snapshot.mime);
    const auto tmpPath = tmp.path();
    const auto r = run({u"filesystem"_s, u"download"_s, cli, tmpPath, u"--file-conflict-strategy"_s, u"remove"_s},
                       0,
                       [this, &tmpPath]() {
                           processedSize(dirSize(tmpPath));
                       });
    if (!r.ok) {
        return failFrom(r, url);
    }
    const auto summary = QJsonDocument::fromJson(r.out.trimmed().split('\n').last()).object();
    if (summary.value(u"failedItems"_s).toInt() > 0) {
        CliResult fake;
        fake.error = summary.value(u"failures"_s).toArray().first().toObject().value(u"error"_s).toString();
        return failFrom(fake, url);
    }

    QString file;
    QDirIterator it(tmpPath, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        file = it.next();
        break;
    }
    if (file.isEmpty()) {
        return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED,
                                       u"Nothing was downloaded. Proton Docs and Sheets can't be downloaded through the CLI; open them in the web app."_s);
    }

    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) {
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_READ, file);
    }
    totalSize(f.size());
    qint64 sent = 0;
    while (!f.atEnd()) {
        if (wasKilled()) {
            return KIO::WorkerResult::fail(KIO::ERR_USER_CANCELED, url.toDisplayString());
        }
        const auto chunk = f.read(1024 * 1024);
        data(chunk);
        sent += chunk.size();
    }
    data(QByteArray());
    processedSize(sent);
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::put(const QUrl &url, int permissions, KIO::JobFlags flags)
{
    if (auto locked = requireAccess(Level::Add, url)) {
        return *locked;
    }
    if (auto refused = refuseMoveFallback(url)) {
        return *refused;
    }
    Q_UNUSED(permissions)
    const auto segs = segments(url);
    if (segs.size() < 2) {
        return KIO::WorkerResult::fail(KIO::ERR_WRITE_ACCESS_DENIED, url.toDisplayString());
    }
    const auto parent = segs.mid(0, segs.size() - 1);
    if (auto err = checkWritableFolder(parent, url)) {
        return *err;
    }
    if (auto err = fetchListing(parent, kWriteMaxAgeMs)) {
        return *err;
    }
    if (const Item *existing = cachedItem(segs)) {
        if (existing->isDir) {
            return KIO::WorkerResult::fail(KIO::ERR_DIR_ALREADY_EXIST, url.toDisplayString());
        }
        if (!(flags & KIO::Overwrite)) {
            return KIO::WorkerResult::fail(KIO::ERR_FILE_ALREADY_EXIST, url.toDisplayString());
        }
        if (auto locked = requireAccess(Level::Full, url)) { // replacing an existing file
            return *locked;
        }
    }

    QTemporaryDir tmp(QDir::tempPath() + u"/kio-protondrive-XXXXXX"_s);
    if (!tmp.isValid()) {
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_WRITE, tmp.path());
    }
    const auto cliName = toCliName(segs.last());
    // The local file name becomes the remote name; '/' can't appear in it, but the UDS
    // stand-in maps back to '/' only in CLI paths, so keep the stand-in on disk and rename after.
    const bool needsRename = cliName.contains(u'/');
    const auto localPath = tmp.path() + u"/"_s + segs.last();
    QFile f(localPath);
    if (!f.open(QIODevice::WriteOnly)) {
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_WRITE, localPath);
    }
    qint64 total = 0;
    while (true) {
        dataReq();
        QByteArray buffer;
        const int n = readData(buffer);
        if (n < 0) {
            return KIO::WorkerResult::fail(KIO::ERR_CANNOT_READ, url.toDisplayString());
        }
        if (n == 0) {
            break;
        }
        if (f.write(buffer) != buffer.size()) {
            return KIO::WorkerResult::fail(KIO::ERR_CANNOT_WRITE, localPath);
        }
        total += n;
    }
    QDateTime mtime;
    if (hasMetaData(u"modified"_s)) {
        mtime = QDateTime::fromString(metaData(u"modified"_s), Qt::ISODate);
        if (mtime.isValid()) {
            f.setFileTime(mtime, QFileDevice::FileModificationTime);
        }
    }
    f.close();

    QString parentCli;
    if (auto err = resolve(parent, &parentCli)) {
        return *err;
    }

    infoMessage(u"Uploading to Proton Drive…"_s);
    // Without full access, a file that appeared since the listing gets a renamed copy instead
    // of a new revision of the existing one.
    QStringList args{u"filesystem"_s, u"upload"_s, localPath, parentCli, u"--file-conflict-strategy"_s,
                     isFull() ? u"create-new-revision"_s : u"rename"_s};
    auto r = run(args, 0);
    if (!r.ok && r.error.contains(u"thumbnail"_s, Qt::CaseInsensitive)) {
        r = run(args + QStringList{u"--skip-thumbnails"_s}, 0);
    }
    if (!r.ok) {
        return failFrom(r, url);
    }
    const auto summary = QJsonDocument::fromJson(r.out.trimmed().split('\n').last()).object();
    if (summary.value(u"failedItems"_s).toInt() > 0) {
        CliResult fake;
        fake.error = summary.value(u"failures"_s).toArray().first().toObject().value(u"error"_s).toString();
        return failFrom(fake, url);
    }
    if (needsRename) {
        // Rare: remote name contains '/'. Uploaded under the stand-in name; fix it up.
        run({u"filesystem"_s, u"rename"_s, parentCli + u"/"_s + esc(segs.last()), cliName});
    }
    processedSize(total);

    Item item;
    item.name = segs.last();
    item.cliName = cliName;
    item.size = total;
    item.mtime = mtime.isValid() ? mtime.toSecsSinceEpoch() : QDateTime::currentSecsSinceEpoch();
    item.mime = guessMime(cliName, {});
    upsert(parent, item);
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::mkdir(const QUrl &url, int permissions)
{
    if (auto locked = requireAccess(Level::Add, url)) {
        return *locked;
    }
    if (auto refused = refuseMoveFallback(url)) {
        return *refused;
    }
    Q_UNUSED(permissions)
    const auto segs = segments(url);
    if (segs.size() < 2) {
        return KIO::WorkerResult::fail(KIO::ERR_WRITE_ACCESS_DENIED, url.toDisplayString());
    }
    const auto parent = segs.mid(0, segs.size() - 1);
    if (auto err = checkWritableFolder(parent, url)) {
        return *err;
    }
    if (auto err = fetchListing(parent, kWriteMaxAgeMs)) {
        return *err;
    }
    if (const Item *existing = cachedItem(segs)) {
        return KIO::WorkerResult::fail(existing->isDir ? KIO::ERR_DIR_ALREADY_EXIST : KIO::ERR_FILE_ALREADY_EXIST, url.toDisplayString());
    }
    QString parentCli;
    if (auto err = resolve(parent, &parentCli)) {
        return *err;
    }
    const auto r = run({u"filesystem"_s, u"create-folder"_s, parentCli, toCliName(segs.last())});
    if (!r.ok) {
        return failFrom(r, url);
    }
    const auto node = QJsonDocument::fromJson(r.out).object();
    Item item = node.isEmpty() ? Item{} : itemFromNode(node);
    if (node.isEmpty()) {
        item.name = segs.last();
        item.cliName = toCliName(segs.last());
        item.isDir = true;
        item.mime = u"inode/directory"_s;
        item.mtime = QDateTime::currentSecsSinceEpoch();
    }
    upsert(parent, item);
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::rename(const QUrl &src, const QUrl &dest, KIO::JobFlags flags)
{
    if (auto locked = requireAccess(Level::Full, src, dest)) {
        if (segments(dest).value(0) != kSettingsSeg) {
            QDir().mkpath(cacheDir());
            QFile f(cacheDir() + kRefusedMoves);
            if (f.open(QIODevice::Append)) {
                f.write(u"%1\t%2\t%3\n"_s
                            .arg(now())
                            .arg(dest.adjusted(QUrl::StripTrailingSlash).toString(), src.adjusted(QUrl::StripTrailingSlash).toString())
                            .toUtf8());
            }
        }
        return *locked;
    }
    const auto s = segments(src);
    const auto d = segments(dest);
    if (s.size() < 2 || d.size() < 2 || s[0] == u"trash"_s || d[0] == u"trash"_s || s[0] != d[0]) {
        // KIO falls back to copy + delete.
        return KIO::WorkerResult::fail(KIO::ERR_UNSUPPORTED_ACTION, src.toDisplayString());
    }
    const auto sParent = s.mid(0, s.size() - 1);
    const auto dParent = d.mid(0, d.size() - 1);
    if (auto err = checkWritableFolder(dParent, dest)) {
        return *err;
    }
    const Item *srcItem = nullptr;
    if (auto err = lookupItem(s, kStatMaxAgeMs, &srcItem)) {
        return *err;
    }
    const Item srcSnap = *srcItem;
    if (s == d) {
        return KIO::WorkerResult::pass();
    }
    if (auto err = clearDestination(d, dest, flags)) {
        return *err;
    }

    QString srcCli;
    if (!srcSnap.uid.isEmpty()) {
        srcCli = u"/my-files/"_s + srcSnap.uid;
    } else if (auto err = resolve(s, &srcCli)) {
        return *err;
    }
    const auto newName = toCliName(d.last());

    if (sParent == dParent) {
        const auto r = run({u"filesystem"_s, u"rename"_s, srcCli, newName});
        if (!r.ok) {
            return failFrom(r, src);
        }
        forget(sParent);
        return KIO::WorkerResult::pass();
    }

    QString destParentCli;
    if (auto err = resolve(dParent, &destParentCli)) {
        return *err;
    }
    const auto r = run({u"filesystem"_s, u"move"_s, srcCli, destParentCli});
    if (!r.ok && (r.error.contains(u"different users"_s) || r.error.contains(u"use `copy`"_s))) {
        return KIO::WorkerResult::fail(KIO::ERR_UNSUPPORTED_ACTION, src.toDisplayString());
    }
    if (auto res = checkItemResults(r, src); !res.success()) {
        return res;
    }
    forget(sParent);
    forget(dParent);
    if (newName != srcSnap.cliName) {
        const QString movedCli = srcSnap.uid.isEmpty() ? destParentCli + u"/"_s + esc(srcSnap.cliName) : srcCli;
        const auto rr = run({u"filesystem"_s, u"rename"_s, movedCli, newName});
        if (!rr.ok) {
            return failFrom(rr, dest);
        }
    }
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::copy(const QUrl &src, const QUrl &dest, int permissions, KIO::JobFlags flags)
{
    if (auto locked = requireAccess(Level::Add, src, dest)) {
        return *locked;
    }
    if (auto refused = refuseMoveFallback(dest, src)) {
        return *refused;
    }
    Q_UNUSED(permissions)
    const auto s = segments(src);
    const auto d = segments(dest);
    if (s.size() < 2 || d.size() < 2 || s[0] == u"trash"_s || d[0] == u"trash"_s) {
        return KIO::WorkerResult::fail(KIO::ERR_UNSUPPORTED_ACTION, src.toDisplayString());
    }
    const auto dParent = d.mid(0, d.size() - 1);
    if (auto err = checkWritableFolder(dParent, dest)) {
        return *err;
    }
    const Item *srcItem = nullptr;
    if (auto err = lookupItem(s, kStatMaxAgeMs, &srcItem)) {
        return *err;
    }
    const Item srcSnap = *srcItem;
    if (auto err = clearDestination(d, dest, flags)) {
        return *err;
    }
    QString srcCli;
    if (!srcSnap.uid.isEmpty()) {
        srcCli = u"/my-files/"_s + srcSnap.uid;
    } else if (auto err = resolve(s, &srcCli)) {
        return *err;
    }
    QString destParentCli;
    if (auto err = resolve(dParent, &destParentCli)) {
        return *err;
    }
    infoMessage(u"Copying on Proton Drive…"_s);
    const auto r = run({u"filesystem"_s, u"copy"_s, srcCli, destParentCli, u"--name"_s, toCliName(d.last())}, 0);
    if (auto res = checkItemResults(r, src); !res.success()) {
        return res;
    }
    forget(dParent);
    return KIO::WorkerResult::pass();
}

KIO::WorkerResult ProtonDriveWorker::del(const QUrl &url, bool isfile)
{
    if (auto locked = requireAccess(Level::Full, url)) {
        return *locked;
    }
    Q_UNUSED(isfile)
    const auto segs = segments(url);
    if (segs.size() < 2) {
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_DELETE, url.toDisplayString());
    }
    const auto parent = segs.mid(0, segs.size() - 1);
    if (segs[0] == u"shared-with-me"_s && segs.size() == 2) {
        return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED,
                                       u"Items shared with you can't be deleted. Use \"Leave share\" from the Proton Drive menu instead."_s);
    }
    if (segs[0] == u"devices"_s && segs.size() == 2) {
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_DELETE, url.toDisplayString());
    }

    QString cli;
    if (segs[0] == u"trash"_s) {
        if (auto err = resolve(segs, &cli)) {
            return *err;
        }
        const auto r = run({u"filesystem"_s, u"delete"_s, cli});
        if (auto res = checkItemResults(r, url); !res.success()) {
            return res;
        }
        forget(parent);
        return KIO::WorkerResult::pass();
    }

    // Everywhere else, "delete" moves the item to Proton Drive's trash (recoverable).
    const Item *item = nullptr;
    if (auto err = lookupItem(segs, kStatMaxAgeMs, &item)) {
        return *err;
    }
    if (!item->uid.isEmpty()) {
        cli = u"/my-files/"_s + item->uid;
    } else if (auto err = resolve(segs, &cli)) {
        return *err;
    }
    const auto r = run({u"filesystem"_s, u"trash"_s, cli});
    if (auto res = checkItemResults(r, url); !res.success()) {
        return res;
    }
    forget(parent);
    forget({u"trash"_s});
    return KIO::WorkerResult::pass();
}

// ===================================================================== entry point

extern "C" Q_DECL_EXPORT int kdemain(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(u"kio_protondrive"_s);
    if (argc != 4) {
        fprintf(stderr, "Usage: kio_protondrive protocol domain-socket1 domain-socket2\n");
        return -1;
    }
    ProtonDriveWorker worker(argv[2], argv[3]);
    worker.dispatchLoop();
    return 0;
}

#include "protondrive.moc"
