#include "dufs_core_impl.h"
#include "logos_sdk.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>
#include <cctype>
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <cstring>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <memory>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

static const char* kVersion = "0.2.7";
static const size_t kMaxRecent = 12;
static const qint64 kMaxImagePreview = 30LL * 1024 * 1024;
static const qint64 kTextPreviewBytes = 64 * 1024;
static const int kMaxPreviewJobs = 3;
// Listing a node's files: it can be slow while the node is busy (a download looking for its holders).
static const int kStorageListMs = 45000;
// Logos Storage shows as one more server, with this id. Its "paths" are "/<cid>".
static const char* kStorageId = "logos-storage";
static const char* kStorageNodeId = "logos-storage-node";
static const int kLocal = 0, kRemote = 1;
// A text preview from Storage needs the whole file first (no ranges): up to this much.
static const qint64 kMaxStorageText = 8LL * 1024 * 1024;
static const int kMaxUploadJobs = 2;
static const qint64 kCacheLimit = 400LL * 1024 * 1024;
// Logos Storage: chunk size, and how long a call may take before it counts as unanswered. start and
// downloadToUrl wait for the network (3.0 waits up to 30 s for a manifest, more than the default timeout).
static const int64_t kChunk = 65536;
static const int kStorageCallMs = 20000;
static const int kStorageStartMs = 60000;
static const int kStorageFetchMs = 90000;
static const int kPollMs = 2000;
static const qint64 kStorageGiveUpMs = 10LL * 60 * 1000;

// ── helpers ─────────────────────────────────────────────────────────────────

static std::string dataDir()
{
    if (const char* e = std::getenv("DUFS_CORE_DATA")) if (*e) return e;
    if (const char* h = std::getenv("HOME")) if (*h) return std::string(h) + "/.dufs-basecamp";
    return "/tmp/.dufs-basecamp";
}

// Typed reads that never throw. json::value() throws on a field of another type, and a reply from a
// server (or anything on the path of a plain-http connection) can have any shape.
static std::string jstr(const json& o, const char* k, const std::string& def)
{
    if (!o.is_object()) return def;
    auto it = o.find(k);
    return (it != o.end() && it->is_string()) ? it->get<std::string>() : def;
}
static int64_t jnum(const json& o, const char* k, int64_t def)
{
    if (!o.is_object()) return def;
    auto it = o.find(k);
    if (it == o.end() || !it->is_number()) return def;
    return it->is_number_float() ? (int64_t)it->get<double>() : it->get<int64_t>();
}
static bool jbool(const json& o, const char* k, bool def)
{
    if (!o.is_object()) return def;
    auto it = o.find(k);
    return (it != o.end() && it->is_boolean()) ? it->get<bool>() : def;
}

// Every network callback runs inside a Qt signal: an exception escaping it terminates the whole
// module process. Wrap them all; log what was swallowed.
template <typename F>
static auto guarded(const char* where, F fn)
{
    return [where, fn](auto&&... args) mutable {
        try {
            // Qt probes a functor with other argument counts (QMetaObject::invokeMethod hands it a
            // return-value slot); only the call that fits is made.
            if constexpr (std::is_invocable_v<F&, decltype(args)...>) fn(std::forward<decltype(args)>(args)...);
            else if constexpr (std::is_invocable_v<F&>) fn();
        }
        catch (const std::exception& e) { std::fprintf(stderr, "[dufs_core] %s: %s\n", where, e.what()); }
        catch (...) { std::fprintf(stderr, "[dufs_core] %s: unknown exception\n", where); }
    };
}

static json readJsonFile(const std::string& path)
{
    std::ifstream f(path);
    if (!f) return json();
    std::stringstream ss; ss << f.rdbuf();
    return json::parse(ss.str(), nullptr, false);
}

// Atomic write, owner-only from the first byte (the file can hold server passwords).
static void writeJsonFile(const std::string& path, const json& j)
{
    const std::string tmp = path + ".tmp";
    const std::string body = j.dump(2);
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    ::fchmod(fd, 0600);
    size_t off = 0;
    while (off < body.size()) {
        ssize_t n = ::write(fd, body.data() + off, body.size() - off);
        if (n <= 0) { ::close(fd); ::unlink(tmp.c_str()); return; }
        off += (size_t)n;
    }
    ::close(fd);
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) fs::remove(tmp, ec);
}

static void ensurePrivateDir(const std::string& d)
{
    std::error_code ec;
    fs::create_directories(d, ec);
    fs::permissions(d, fs::perms::owner_all, fs::perm_options::replace, ec);
}

static std::string lower(std::string s)
{
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static std::string extOf(const std::string& name)
{
    auto dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return "";
    return lower(name.substr(dot + 1));
}

static std::string kindOf(const std::string& name, bool dir)
{
    if (dir) return "dir";
    static const std::vector<std::string> img = {"jpg","jpeg","png","gif","webp","bmp","svg","ico"};
    static const std::vector<std::string> txt = {"txt","md","json","yaml","yml","toml","ini","cfg","conf","log","csv","tsv",
        "xml","html","htm","css","js","ts","tsx","jsx","mjs","py","rs","go","c","h","cpp","hpp","cc","java","kt","sh","bash",
        "nix","qml","sql","lua","rb","php","swift","env","gitignore","dockerfile","service","lock"};
    static const std::vector<std::string> vid = {"mp4","mkv","webm","mov","avi","m4v"};
    static const std::vector<std::string> aud = {"mp3","flac","ogg","opus","wav","m4a","aac"};
    static const std::vector<std::string> arc = {"zip","tar","gz","tgz","xz","bz2","7z","rar","zst","lgx","apk","deb"};
    static const std::vector<std::string> doc = {"pdf","odt","docx","doc","xlsx","ods","pptx","odp","epub"};
    const std::string e = extOf(name);
    auto in = [&](const std::vector<std::string>& v) { for (auto& x : v) if (x == e) return true; return false; };
    if (in(img)) return "image";
    if (in(txt)) return "text";
    if (in(vid)) return "video";
    if (in(aud)) return "audio";
    if (in(arc)) return "archive";
    if (in(doc)) return "document";
    const std::string n = lower(name);
    if (n == "readme" || n == "license" || n == "makefile" || n == "dockerfile") return "text";
    return "file";
}

// "/a/b" -> "/a/b/" ; "" -> "/"
static std::string normDir(std::string p)
{
    if (p.empty() || p[0] != '/') p = "/" + p;
    if (p.back() != '/') p += "/";
    return p;
}

static std::string parentOf(const std::string& path)
{
    std::string p = path;
    if (p.size() > 1 && p.back() == '/') p.pop_back();
    auto slash = p.find_last_of('/');
    if (slash == std::string::npos) return "/";
    return p.substr(0, slash + 1);
}

static std::string baseName(const std::string& path)
{
    std::string p = path;
    if (p.size() > 1 && p.back() == '/') p.pop_back();
    auto slash = p.find_last_of('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

static std::string localPathFrom(std::string p)
{
    if (p.rfind("file://", 0) == 0) return QUrl(QString::fromStdString(p)).toLocalFile().toStdString();
    return p;
}

static std::string httpError(QNetworkReply* r)
{
    const QString moved = r->property("dufsRedirect").toString();
    if (!moved.isEmpty())
        return "The server redirected to another address (" + moved.toStdString() +
               "). Not followed, so your login is not sent there. Add that address as a server if you trust it.";
    const int code = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    switch (code) {
        case 401: return "The server wants a login, or the user name or password is wrong.";
        case 403: return "The server does not allow this (check its --allow-* flags or your login).";
        case 404: return "Not found on the server. It may have been moved or deleted.";
        case 409: return "Conflict: something with that name already exists.";
        case 413: return "The server refused the file as too large.";
        default: break;
    }
    if (code >= 400) return "The server answered HTTP " + std::to_string(code) + ".";
    switch (r->error()) {
        case QNetworkReply::ConnectionRefusedError: return "Connection refused. Is dufs running on that address and port?";
        case QNetworkReply::HostNotFoundError: return "Host not found. Check the server address.";
        case QNetworkReply::TimeoutError:
        case QNetworkReply::OperationCanceledError: return "The server did not answer in time.";
        default: break;
    }
    return r->errorString().toStdString();
}

// ── state ───────────────────────────────────────────────────────────────────

struct Server {
    std::string id, name, url, user, password, lastPath = "/";
};

// A pinned or recently opened file/folder: a path ("/a/b.md", or "/a/" for a folder) on a server.
struct Place {
    std::string server, path;
    qint64 at = 0;
};

struct Transfer {
    std::string id, kind, name, path, local, state = "queued", error;
    qint64 done = 0, total = 0;
    QPointer<QNetworkReply> reply;
    QFile* file = nullptr;
    std::string serverId, dir;
    // Logos Storage: its session, the CID, the phase (http | storage) of a two-step copy, a temp file,
    // the file Storage writes, where the file came from, and the manifests named like it before.
    std::string session, cid, phase, tmp, storagePath, from, uploadName;
    std::vector<std::string> before;
    qint64 started = 0;
    int tries = 0;
    int node = 0;                            // which Storage node (kLocal / kRemote)
    int copyTo = -1;                         // "copy": the node it goes to, once read from `node`
    bool copyUp = false;                     // "copy", second half: uploading into copyTo
    bool uploading() const { return kind == "store" || kind == "promote" || (kind == "copy" && copyUp); }
};

// Where a file in Storage came from (Storage itself keeps only its name).
struct StoredMeta {
    std::string name, from;
    qint64 at = 0;
};

struct Preview {
    std::string state, file, text, error;
    bool truncated = false;
};

struct DufsCorePrivate {
    DufsCoreImpl* q;
    QNetworkAccessManager* nam = nullptr;
    std::vector<Server> servers;
    std::string currentId;
    std::vector<Place> pins, recent;

    // listing of the current folder
    std::string path = "/";
    std::string query;
    bool loading = false;
    std::string listError;
    // A folder that answered with a page instead of a listing (a web server, or an index.html):
    // its address, and what came back (html, md or text) to show in place of the listing.
    std::string pageUrl, pageKind, pageText;
    bool pageCut = false;
    json entries = json::array();
    json perms = json::object();
    quint64 listGen = 0;
    QPointer<QNetworkReply> listReply;

    std::string notice, noticeKind;
    qint64 noticeAt = 0;

    std::vector<Transfer> transfers;
    std::map<std::string, Preview> previews;
    std::deque<std::string> previewQueue;
    int previewJobs = 0;
    std::string viewDir;

    bool emitPending = false;

    // Logos Storage
    QObject* loop = nullptr;                 // this thread, for callbacks that come from another
    // One per node: this computer's (storage_module) and one elsewhere (storage_gateway, when url is set).
    struct StNode {
        std::string url;                     // kRemote: the node's REST url
        bool init = false, hostOwned = false, listing = false, events = false;
        std::string state = "off", error;    // off | starting | ready | error
        json files = json::array();
        std::map<std::string, std::vector<std::string>> byName;
        std::map<std::string, int64_t> size;
        std::string peerId;                  // the node's own peer ID and dialable addresses (debug())
        json addrs = json::array();
        // CIDs this node has only the manifest of: an "add" still arriving, or one that never came.
        // Storage lists a dataset once its manifest is in, before (and without) its data.
        std::set<std::string> incomplete;
        bool relistArmed = false;            // a refresh failed after a good listing: one more is due
        std::string version;                 // kLocal: storage_module's version (the view hints below 3.2.0)
    };
    StNode nodes[2];
    bool stPollArmed = false, stAdvertise = true;
    std::map<std::string, StoredMeta> stIndex;              // cid -> where it came from (storage.json)
    std::map<std::string, std::string> stSessions;          // "<node>|<Storage session>" -> transfer id
    // Previews of files in Storage: "<node>|<cid>" downloading into the cache -> which preview it is for.
    struct StoragePreview { std::string path, part, target; qint64 size = 0, started = 0; bool image = false; int node = 0; };
    std::map<std::string, StoragePreview> stPreviewWait;
    // "<node>|<cid>" -> transfers waiting for that CID's manifest before their download starts.
    std::map<std::string, std::vector<std::string>> stManifestWait;

    explicit DufsCorePrivate(DufsCoreImpl* qq) : q(qq), loop(new QObject()) {}
    ~DufsCorePrivate() { delete loop; }

    // A transfer of this CID already running on this node (the other node may fetch it at the same time).
    bool storageBusy(const std::string& cid, int n)
    {
        for (auto& t : transfers)
            if (t.state == "running" && t.cid == cid && (t.node == n || (t.kind == "copy" && t.copyTo == n))) return true;
        return false;
    }

    QNetworkAccessManager* net()
    {
        if (!nam) nam = new QNetworkAccessManager();
        return nam;
    }

    Server* current()
    {
        for (auto& s : servers) if (s.id == currentId) return &s;
        return nullptr;
    }
    Server* find(const std::string& id)
    {
        for (auto& s : servers) if (s.id == id) return &s;
        return nullptr;
    }

    // ── persistence
    std::string serversFile() const { return dataDir() + "/servers.json"; }
    void load()
    {
        ensurePrivateDir(dataDir());
        json j = readJsonFile(serversFile());
        if (!j.is_object()) return;
        auto it = j.find("servers");
        if (it != j.end() && it->is_array()) {
            for (auto& s : *it) {
                if (!s.is_object()) continue;
                Server sv;
                sv.id = jstr(s, "id", ""); sv.name = jstr(s, "name", ""); sv.url = jstr(s, "url", "");
                sv.user = jstr(s, "user", ""); sv.password = jstr(s, "password", "");
                sv.lastPath = jstr(s, "lastPath", "/");
                if (!sv.id.empty() && !sv.url.empty()) servers.push_back(sv);
            }
        }
        auto places = [&](const char* key, std::vector<Place>& out) {
            auto pl = j.find(key);
            if (pl == j.end() || !pl->is_array()) return;
            for (auto& x : *pl) {
                if (!x.is_object()) continue;
                Place p{jstr(x, "server", ""), jstr(x, "path", ""), (qint64)jnum(x, "at", 0)};
                if (find(p.server) && !p.path.empty() && p.path[0] == '/') out.push_back(p);
            }
        };
        places("pins", pins);
        places("recent", recent);
        if (recent.size() > kMaxRecent) recent.resize(kMaxRecent);
        currentId = jstr(j, "current", "");
        if (currentId == kStorageId || currentId == kStorageNodeId) path = "/";
        else if (!find(currentId)) currentId = servers.empty() ? "" : servers.front().id;
        if (auto* s = current()) path = normDir(s->lastPath);
    }
    void save()
    {
        json arr = json::array();
        for (auto& s : servers)
            arr.push_back({{"id", s.id}, {"name", s.name}, {"url", s.url}, {"user", s.user},
                           {"password", s.password}, {"lastPath", s.lastPath}});
        writeJsonFile(serversFile(), {{"servers", arr}, {"current", currentId},
                                      {"pins", placesJson(pins)}, {"recent", placesJson(recent)}});
    }

    // ── URLs / requests
    static std::string normUrl(std::string u)
    {
        while (!u.empty() && (u.back() == ' ' || u.back() == '\n')) u.pop_back();
        while (!u.empty() && u.front() == ' ') u.erase(0, 1);
        if (u.find("://") == std::string::npos) u = "http://" + u;
        while (u.size() > 8 && u.back() == '/') u.pop_back();
        return u;
    }
    QUrl urlFor(const Server& s, const std::string& p) const
    {
        QUrl u(QString::fromStdString(s.url));
        QString base = u.path(QUrl::FullyDecoded);
        while (base.endsWith('/')) base.chop(1);
        u.setPath(base + QString::fromStdString(p), QUrl::DecodedMode);
        return u;
    }
    std::string publicUrl(const Server& s, const std::string& p) const
    {
        return urlFor(s, p).toString(QUrl::FullyEncoded).toStdString();
    }
    QNetworkRequest request(const Server& s, const QUrl& u, int timeoutMs) const
    {
        QNetworkRequest r(u);
        // Redirects are checked per reply (watch()): only within the same scheme, host and port,
        // because the login travels as a header and must never reach another host.
        r.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);
        r.setTransferTimeout(timeoutMs);
        if (!s.user.empty()) {
            QByteArray cred = QByteArray::fromStdString(s.user + ":" + s.password).toBase64();
            r.setRawHeader("Authorization", "Basic " + cred);
        }
        return r;
    }

    // Follow a redirect only if it stays on the same origin as the request; otherwise stop with an
    // error the user can read (httpError picks up the "dufsRedirect" property).
    QNetworkReply* watch(QNetworkReply* r)
    {
        const QUrl origin = r->request().url();
        QObject::connect(r, &QNetworkReply::redirected, guarded("redirect", [r, origin](const QUrl& to) {
            const QUrl dest = origin.resolved(to);
            if (dest.scheme() == origin.scheme() && dest.host() == origin.host()
                && dest.port(origin.scheme() == "https" ? 443 : 80) == origin.port(origin.scheme() == "https" ? 443 : 80)) {
                r->redirectAllowed();
            } else {
                r->setProperty("dufsRedirect", dest.toString(QUrl::RemoveUserInfo | QUrl::RemoveQuery));
                r->abort();
            }
        }));
        return r;
    }

    // ── notices + state push
    void note(const std::string& msg, const std::string& kind)
    {
        notice = msg; noticeKind = kind; noticeAt = QDateTime::currentMSecsSinceEpoch();
    }
    void changed()
    {
        // Coalesce bursts (upload progress) into one push per ~250 ms.
        if (emitPending) return;
        emitPending = true;
        QTimer::singleShot(250, [this] { emitPending = false; q->stateChanged(state().dump()); });
    }

    static json placesJson(const std::vector<Place>& v)
    {
        json a = json::array();
        for (auto& p : v) a.push_back({{"server", p.server}, {"path", p.path}, {"at", p.at}});
        return a;
    }
    static void dropPlace(std::vector<Place>& v, const std::string& server, const std::string& path)
    {
        v.erase(std::remove_if(v.begin(), v.end(), [&](const Place& p) {
            return p.server == server && (path.empty() || p.path == path);
        }), v.end());
    }

    // Every file name the nodes know, by CID (the view labels pinned/recent Storage files with it).
    json storageNames() const
    {
        json out = json::array();
        std::set<std::string> seen;
        for (auto& N : nodes)
            for (auto& f : N.files) {
                const std::string cid = jstr(f, "cid", "");
                if (seen.insert(cid).second) out.push_back({{"cid", cid}, {"name", jstr(f, "name", "")}});
            }
        return out;
    }
    json state()
    {
        json sv = json::array();
        for (auto& s : servers)
            sv.push_back({{"id", s.id}, {"name", s.name}, {"url", s.url}, {"user", s.user},
                          {"hasPassword", !s.password.empty()}});
        // Logos Storage, listed like a server: the same browsing, previews and transfers.
        auto storageRow = [&](int n, const char* id, const std::string& name) {
            const StNode& N = nodes[n];
            int count = (int)N.files.size();
            sv.push_back({{"id", id}, {"name", name}, {"url", N.url}, {"user", ""}, {"hasPassword", false},
                          {"storage", true}, {"remote", n == kRemote}, {"state", N.state}, {"stateError", N.error},
                          {"count", count}});
        };
        storageRow(kLocal, kStorageId, "Logos Storage");
        if (!nodes[kRemote].url.empty()) storageRow(kRemote, kStorageNodeId, "Storage node");
        json tr = json::array();
        for (auto& t : transfers)
            tr.push_back({{"id", t.id}, {"kind", t.kind}, {"name", t.name}, {"path", t.path}, {"local", t.local},
                          {"state", t.state}, {"error", t.error}, {"done", t.done}, {"total", t.total},
                          {"cid", t.cid}, {"phase", t.phase}, {"server", t.serverId}});
        json pv = json::object();
        for (auto& [k, p] : previews) {
            json o = {{"state", p.state}};
            if (!p.file.empty()) o["file"] = p.file;
            if (!p.text.empty()) o["text"] = p.text;
            if (!p.error.empty()) o["error"] = p.error;
            if (p.truncated) o["truncated"] = true;
            pv[k] = o;
        }
        Server* s = current();
        return {
            {"ok", true},
            {"version", kVersion},
            {"servers", sv},
            {"current", currentId},
            {"baseUrl", s ? s->url : ""},
            {"path", path},
            {"query", query},
            {"loading", loading},
            {"error", listError},
            {"page", pageUrl.empty() ? json(nullptr)
                                     : json{{"url", pageUrl}, {"kind", pageKind}, {"text", pageText}, {"truncated", pageCut}}},
            {"entries", entries},
            {"perms", perms},
            {"transfers", tr},
            {"previews", pv},
            {"pins", placesJson(pins)},
            {"recent", placesJson(recent)},
            {"previewCache", !viewDir.empty()},
            {"downloadsDir", QStandardPaths::writableLocation(QStandardPaths::DownloadLocation).toStdString()},
            {"storage", {{"advertise", stAdvertise}, {"node", nodes[kRemote].url}, {"hostOwned", nodes[kLocal].hostOwned},
                         {"localVersion", nodes[kLocal].version},
                         {"files", storageNames()}}},
            {"notice", notice},
            {"noticeKind", noticeKind},
            {"noticeAt", noticeAt},
        };
    }

    // ── listing
    void list()
    {
        Server* s = current();
        if (listReply) { listReply->abort(); listReply = nullptr; }
        entries = json::array();
        listError.clear();
        pageUrl.clear(); pageKind.clear(); pageText.clear(); pageCut = false;
        if (onStorage()) {
            ++listGen;
            previews.clear();
            previewQueue.clear();
            path = "/";
            perms = {{"upload", true}, {"delete", true}, {"search", true}, {"archive", false},
                     {"mkdir", false}, {"rename", false}, {"storage", true}};
            ensureStorage(currentNode());
            storageEntries();
            listStorage(currentNode());
            changed();
            return;
        }
        // Coming from Storage: its permissions (no folders, no rename) are not this server's.
        if (perms.contains("storage")) perms = json::object();
        if (!s) { loading = false; perms = json::object(); changed(); return; }
        loading = true;
        previews.clear();
        previewQueue.clear();
        const quint64 gen = ++listGen;
        QUrl u = urlFor(*s, path);
        QUrlQuery qq;
        if (!query.empty()) qq.addQueryItem("q", QString::fromStdString(query));
        qq.addQueryItem("json", "");
        u.setQuery(qq);
        QNetworkReply* r = watch(net()->get(request(*s, u, 15000)));
        listReply = r;
        const std::string sid = s->id;
        const std::string folderUrl = query.empty() ? publicUrl(*s, path) : "";
        QObject::connect(r, &QNetworkReply::finished, guarded("list", [this, r, gen, sid, folderUrl] {
            r->deleteLater();
            if (gen != listGen) return;
            listReply = nullptr;
            loading = false;
            if (r->error() != QNetworkReply::NoError) {
                listError = httpError(r);
                pageUrl = folderUrl;   // still something to open in the browser or copy
                perms = json::object();
                changed();
                return;
            }
            const QByteArray body = r->readAll();
            json j = json::parse(body.toStdString(), nullptr, false);
            auto pathsIt = j.is_object() ? j.find("paths") : j.end();
            if (!j.is_object() || pathsIt == j.end() || !pathsIt->is_array()) {
                showPage(r, body, folderUrl);
                perms = json::object();
                changed();
                return;
            }
            if (!jbool(j, "dir_exists", true) && query.empty()) {
                listError = "This folder does not exist on the server (any more).";
                changed();
                return;
            }
            perms = {{"upload", jbool(j, "allow_upload", false)}, {"delete", jbool(j, "allow_delete", false)},
                     {"search", jbool(j, "allow_search", false)}, {"archive", jbool(j, "allow_archive", false)}};
            Server* sv = find(sid);
            std::vector<json> dirs, files;
            for (auto& p : *pathsIt) {
                if (!p.is_object()) continue;
                const std::string type = jstr(p, "path_type", "File");
                const bool dir = type.find("Dir") != std::string::npos;
                const std::string name = jstr(p, "name", "");
                if (name.empty() || name.find('\0') != std::string::npos) continue;
                // In search results dufs gives the path relative to the searched folder.
                std::string full = path + name;
                if (dir) full = normDir(full);
                json e = {{"name", baseName(full)}, {"rel", name}, {"path", full}, {"dir", dir}, {"kind", kindOf(name, dir)},
                          {"size", jnum(p, "size", 0)}, {"mtime", jnum(p, "mtime", 0)},
                          {"url", sv ? publicUrl(*sv, full) : ""}};
                (dir ? dirs : files).push_back(e);
            }
            auto byName = [](const json& a, const json& b) {
                return lower(a["name"].get<std::string>()) < lower(b["name"].get<std::string>());
            };
            std::sort(dirs.begin(), dirs.end(), byName);
            std::sort(files.begin(), files.end(), byName);
            for (auto& e : dirs) entries.push_back(e);
            for (auto& e : files) entries.push_back(e);
            changed();
        }));
    }

    // The folder answered with something other than a dufs listing: a web server's page (often a
    // folder's index.html), Markdown or text. Kept to show instead of the listing.
    void showPage(QNetworkReply* r, const QByteArray& body, const std::string& url)
    {
        pageUrl = url;
        const QString type = r->header(QNetworkRequest::ContentTypeHeader).toString().toLower();
        const QString file = r->url().path().toLower();
        if (type.contains("html")) pageKind = "html";
        else if (type.contains("markdown") || file.endsWith(".md") || file.endsWith(".markdown")) pageKind = "md";
        else if (type.startsWith("text/") || type.contains("json")) pageKind = "text";
        const QByteArray head = body.left(kTextPreviewBytes);
        if (!pageKind.empty() && !looksBinary(head)) {
            pageText = QString::fromUtf8(head).toStdString();
            pageCut = body.size() > kTextPreviewBytes;
        } else {
            pageKind.clear();
        }
        listError = pageKind == "html" ? "This folder is a web page, not a dufs listing."
                  : !pageKind.empty()  ? "This address gives a document, not a dufs listing."
                                       : "That address answered, but not like a dufs server (no JSON listing).";
    }

    void simpleOp(const QByteArray& verb, const std::string& target, const std::string& destination,
                  const std::string& okMsg)
    {
        Server* s = current();
        if (!s) return;
        QNetworkRequest req = request(*s, urlFor(*s, target), 30000);
        if (!destination.empty()) {
            req.setRawHeader("Destination", urlFor(*s, destination).toString(QUrl::FullyEncoded).toUtf8());
            req.setRawHeader("Overwrite", "F");
        }
        QNetworkReply* r = watch(net()->sendCustomRequest(req, verb));
        QObject::connect(r, &QNetworkReply::finished, guarded("op", [this, r, okMsg] {
            r->deleteLater();
            if (r->error() != QNetworkReply::NoError) note(httpError(r), "error");
            else note(okMsg, "ok");
            list();
        }));
    }

    // ── transfers
    Transfer* transfer(const std::string& id)
    {
        for (auto& t : transfers) if (t.id == id) return &t;
        return nullptr;
    }
    static std::string newId() { return QUuid::createUuid().toString(QUuid::Id128).left(12).toStdString(); }

    void pumpUploads()
    {
        int running = 0;
        for (auto& t : transfers) if (t.kind == "upload" && t.state == "running") running++;
        for (auto& t : transfers) {
            if (running >= kMaxUploadJobs) break;
            if (t.kind != "upload" || t.state != "queued") continue;
            startUpload(t);
            running++;
        }
    }

    void finishTransfer(const std::string& id, QNetworkReply* r, bool refreshIfHere)
    {
        Transfer* t = transfer(id);
        if (!t) return;
        if (t->file) { t->file->close(); delete t->file; t->file = nullptr; }
        const bool cancelled = t->state == "cancelled";
        const bool failed = !cancelled && r->error() != QNetworkReply::NoError;
        std::error_code ec;
        if (t->kind == "download" && (cancelled || failed)) fs::remove(t->local + ".part", ec);
        if (t->kind == "download" && !cancelled && !failed) {
            fs::rename(t->local + ".part", t->local, ec);
            if (ec) { t->state = "failed"; t->error = "Downloaded, but could not save to " + t->local + "."; fs::remove(t->local + ".part", ec); }
        }
        if (cancelled || t->state == "failed") {
            // already final
        } else if (failed) {
            t->state = "failed";
            t->error = httpError(r);
        } else {
            t->state = "done";
            if (t->total > 0) t->done = t->total;
            else t->total = t->done;
        }
        t->reply = nullptr;
        const std::string tdir = t->dir, tsid = t->serverId;
        if (refreshIfHere && tsid == currentId && tdir == path && query.empty()) list();
        pumpUploads();
        changed();
    }

    void startUpload(Transfer& t)
    {
        Server* s = find(t.serverId);
        if (!s) { t.state = "failed"; t.error = "The server was removed."; return; }
        auto* f = new QFile(QString::fromStdString(t.local));
        if (!f->open(QIODevice::ReadOnly)) {
            t.state = "failed"; t.error = "Cannot read the local file."; delete f; return;
        }
        t.file = f;
        t.total = f->size();
        t.state = "running";
        QNetworkRequest req = request(*s, urlFor(*s, t.path), 120000);
        req.setHeader(QNetworkRequest::ContentLengthHeader, t.total);
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/octet-stream");
        QNetworkReply* r = watch(net()->put(req, f));
        t.reply = r;
        const std::string id = t.id;
        QObject::connect(r, &QNetworkReply::uploadProgress, guarded("upload progress", [this, id](qint64 sent, qint64 total) {
            if (Transfer* x = transfer(id)) { x->done = sent; if (total > 0) x->total = total; changed(); }
        }));
        QObject::connect(r, &QNetworkReply::finished, guarded("upload", [this, id, r] { r->deleteLater(); finishTransfer(id, r, true); }));
    }

    void startDownload(Transfer& t, bool zip)
    {
        Server* s = find(t.serverId);
        if (!s) { t.state = "failed"; t.error = "The server was removed."; return; }
        std::error_code ec; fs::create_directories(fs::path(t.local).parent_path(), ec);
        // Write next to the target and rename on success, so a failed or cancelled download never
        // destroys a file the user chose to replace.
        auto* f = new QFile(QString::fromStdString(t.local + ".part"));
        if (!f->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            t.state = "failed"; t.error = "Cannot write to " + t.local + "."; delete f; return;
        }
        t.file = f;
        t.state = "running";
        QUrl u = urlFor(*s, t.path);
        if (zip) u.setQuery("zip");
        QNetworkReply* r = watch(net()->get(request(*s, u, 120000)));
        t.reply = r;
        const std::string id = t.id;
        QObject::connect(r, &QNetworkReply::readyRead, guarded("download read", [this, id, r] {
            Transfer* x = transfer(id);
            if (!x || !x->file) return;
            if (r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() >= 400) return;
            x->file->write(r->readAll());
        }));
        QObject::connect(r, &QNetworkReply::downloadProgress, guarded("download progress", [this, id](qint64 got, qint64 total) {
            if (Transfer* x = transfer(id)) { x->done = got; if (total > 0) x->total = total; changed(); }
        }));
        QObject::connect(r, &QNetworkReply::finished, guarded("download", [this, id, r] { r->deleteLater(); finishTransfer(id, r, false); }));
    }

    // ── Logos Storage
    // The node is shared: on Basecamp 0.3 the host inits and starts it, and other modules use it too,
    // so this module never stops, restarts or reconfigures it. Calls that can wait on the network
    // (download, fetch) go through the *AsyncResult variants with an explicit timeout; completion
    // comes from the module's events, with polling as the fallback (one host build lost them).
    void onLoop(std::function<void()> fn)
    {
        // Storage callbacks may run on another thread; the state lives on this one.
        QMetaObject::invokeMethod(loop, guarded("storage", std::move(fn)), Qt::QueuedConnection);
    }
    static std::string resStr(const StdLogosResult& r)
    {
        return r.value.is_string() ? r.value.get<std::string>() : std::string();
    }
    std::string storageFile() const { return dataDir() + "/storage.json"; }
    std::string storageTmp(const std::string& id) const { return dataDir() + "/storage-tmp/" + id; }
    void loadStorage()
    {
        json j = readJsonFile(storageFile());
        stAdvertise = jbool(j, "advertise", true);
        nodes[kRemote].url = jstr(j, "node", "");
        // Manifest-only CIDs per node ("0" this computer's, "1" the node elsewhere).
        if (j.is_object() && j.contains("incomplete") && j["incomplete"].is_object())
            for (int n : {kLocal, kRemote}) {
                const std::string k = std::to_string(n);
                if (j["incomplete"].contains(k) && j["incomplete"][k].is_array())
                    for (auto& c : j["incomplete"][k]) if (c.is_string()) nodes[n].incomplete.insert(c.get<std::string>());
            }
        auto it = j.is_object() ? j.find("files") : j.end();
        if (it == j.end() || !it->is_object()) return;
        for (auto& [cid, m] : it->items())
            stIndex[cid] = StoredMeta{jstr(m, "name", ""), jstr(m, "from", ""), (qint64)jnum(m, "at", 0)};
    }
    void saveStorage()
    {
        json files = json::object();
        for (auto& [cid, m] : stIndex) files[cid] = {{"name", m.name}, {"from", m.from}, {"at", m.at}};
        json inc = json::object();
        for (int n : {kLocal, kRemote}) inc[std::to_string(n)] = std::vector<std::string>(nodes[n].incomplete.begin(), nodes[n].incomplete.end());
        writeJsonFile(storageFile(), {{"advertise", stAdvertise}, {"node", nodes[kRemote].url}, {"incomplete", inc}, {"files", files}});
    }

    // Two Storage nodes, each listed as a "server": this computer's (storage_module, the host's node)
    // and, when set, one elsewhere through storage_gateway. Both modules have the same API, so every
    // call is written once: withStorage(n, [&](auto& sm) { sm.…; }).
    template <typename F> void withStorage(int n, F&& f)
    {
        if (n == kLocal) f(q->modules().storage_module);
        else f(q->modules().storage_gateway);
    }
    static std::string sessKey(int n, const std::string& s) { return std::to_string(n) + "|" + s; }
    int nodeOfServer(const std::string& id) const
    {
        if (id == kStorageId) return kLocal;
        if (id == kStorageNodeId && !nodes[kRemote].url.empty()) return kRemote;
        return -1;
    }
    int currentNode() const { return nodeOfServer(currentId); }
    bool onStorage() const { return currentNode() >= 0; }
    // The node a Storage call without a choice goes to: the one being browsed, else this computer's.
    int activeNode() const { return currentNode() >= 0 ? currentNode() : kLocal; }

    void ensureStorage(int n)
    {
        StNode& N = nodes[n];
        if (N.init) return;
        if (n == kRemote && N.url.empty()) return;
        N.init = true;
        N.state = "starting";
        N.error.clear();
        bool failed = false;
        withStorage(n, [&](auto& sm) {
            if (N.events) return;
            try {
                sm.onStorageUploadDone([this, n](const std::string& p) { onLoop([this, n, p] { uploadDone(n, json::parse(p, nullptr, false)); }); });
                sm.onStorageDownloadDone([this, n](const std::string& p) { onLoop([this, n, p] { downloadDone(n, json::parse(p, nullptr, false)); }); });
                sm.onStorageUploadProgress([this, n](const std::string& p) { onLoop([this, n, p] { progress(n, json::parse(p, nullptr, false)); }); });
                sm.onStorageDownloadProgress([this, n](const std::string& p) { onLoop([this, n, p] { progress(n, json::parse(p, nullptr, false)); }); });
                sm.onStorageDownloadManifestDone([this, n](const std::string& p) { onLoop([this, n, p] {
                    json j = json::parse(p, nullptr, false);
                    manifestDone(n, jstr(j, "cid", ""), jbool(j, "success", false), jstr(j, "error", ""));
                }); });
                sm.onStorageRemoveDone([this, n](const std::string& p) { onLoop([this, n, p] {
                    json j = json::parse(p, nullptr, false);
                    if (!jbool(j, "success", true)) note("Could not remove it from Storage: " + jstr(j, "error", "unknown error"), "error");
                    listStorage(n);
                }); });
                sm.onStorageStart([this, n](const std::string& p) { onLoop([this, n, p] {
                    json j = json::parse(p, nullptr, false);
                    // The gateway says here whether its node answers.
                    if (!jbool(j, "success", true)) {
                        nodes[n].state = "error"; nodes[n].error = jstr(j, "message", "The Storage node did not answer.");
                        storageEntries(); changed(); return;
                    }
                    listStorage(n);
                }); });
                N.events = true;
            } catch (const std::exception& e) {
                N.state = "error"; N.error = std::string("Logos Storage is not available: ") + e.what();
                failed = true;
            }
        });
        if (failed) { changed(); return; }
        bool inited = false;
        if (n == kLocal) {
            // A host that leaves Storage alone gets the node set up here, with its defaults (the public
            // logos.test network). On Basecamp 0.3 init() is refused: the node is the host's, used as it is.
            // From storage_module 3.2.0 init("{}") fails ("--nat=auto requires --bootstrap-node"): the
            // network's bootstrap nodes come with loadConfigOrDefault()'s configuration, as its docs ask.
            std::string cfg = "{}";
            try {
                const StdLogosResult c = q->modules().storage_module.loadConfigOrDefault();
                if (c.success && !resStr(c).empty()) cfg = resStr(c);
            } catch (...) {}
            try { inited = q->modules().storage_module.init(cfg); } catch (...) { inited = false; }
            N.hostOwned = !inited;
        } else {
            // A node elsewhere: the gateway is told where it is.
            try { inited = q->modules().storage_gateway.init(json({{"url", N.url}}).dump()); } catch (...) { inited = false; }
            if (!inited) {
                N.state = "error"; N.error = "That address does not look like a Storage node's (http://host:port).";
                changed();
                return;
            }
        }
        // Which storage_module: before 3.1 it is on the old Storage network, and before 3.2 relays cut a
        // transfer off after 128 KiB, so a stuck download can say what would fix it.
        if (n == kLocal)
            q->modules().storage_module.moduleVersionAsyncResult([this](logos::AsyncResult<std::string> ar) {
                if (!ar.ok()) return;
                const std::string v = ar.value;
                onLoop([this, v] { nodes[kLocal].version = v; changed(); });
            }, kStorageCallMs);
        // start() also when the host started it already: harmless, and it answers either way.
        const std::string what = n == kLocal ? "Logos Storage did not answer (" : "The Storage gateway did not answer (";
        const std::string hint = n == kLocal ? "). Is storage_module installed?" : "). Is storage_gateway installed?";
        withStorage(n, [&](auto& sm) {
            sm.startAsyncResult([this, n, what, hint](logos::AsyncResult<bool> ar) {
                const bool answered = ar.ok();
                const std::string err = answered ? std::string() : ar.error.code;
                onLoop([this, n, answered, err, what, hint] {
                    if (!answered) { nodes[n].state = "error"; nodes[n].error = what + err + hint; storageEntries(); changed(); return; }
                    listStorage(n);
                });
            }, kStorageStartMs);
        });
        changed();
    }

    // What the node holds: manifests(), with where each file came from.
    void listStorage(int n)
    {
        StNode& N = nodes[n];
        if (!N.init) return;
        N.listing = true;
        withStorage(n, [&](auto& sm) { sm.manifestsAsyncResult([this, n](logos::AsyncResult<StdLogosResult> ar) {
            json arr;
            std::string err;
            if (!ar.ok()) err = "Logos Storage did not answer (" + ar.error.code + ").";
            else if (!ar.value.success) err = ar.value.error.empty() ? "Logos Storage refused to list its files." : ar.value.error;
            else {
                arr = ar.value.value;
                if (arr.is_string()) arr = json::parse(arr.get<std::string>(), nullptr, false);
            }
            onLoop([this, n, arr, err] { gotManifests(n, arr, err); });
        }, kStorageListMs); });
        changed();
    }
    // A Storage "server"'s listing: its files as entries like a dufs folder's, at "/<cid>", with the
    // CID and where each came from. Search filters by name. Rebuilt whenever the node's list comes in
    // (previews are kept: the same path is the same CID, the same bytes).
    void storageEntries()
    {
        const int n = currentNode();
        if (n < 0) return;
        const StNode& N = nodes[n];
        loading = N.state == "starting" || (N.listing && N.files.empty());
        listError = N.state == "error" ? N.error : "";
        json out = json::array();
        const std::string q = lower(query);
        for (auto& f : N.files) {
            const std::string name = jstr(f, "name", "");
            if (!q.empty() && lower(name).find(q) == std::string::npos) continue;
            const std::string cid = jstr(f, "cid", "");
            out.push_back({{"name", name}, {"rel", name}, {"path", "/" + cid}, {"dir", false},
                           {"kind", kindOf(name, false)}, {"size", jnum(f, "size", 0)},
                           {"mtime", jnum(f, "at", 0)}, {"url", ""}, {"cid", cid},
                           {"from", jstr(f, "from", "")}, {"mime", jstr(f, "mime", "")},
                           // "arriving" (an add still running) or "missing" (only the manifest came)
                           {"partial", !N.incomplete.count(cid) ? "" : storageBusy(cid, n) ? "arriving" : "missing"}});
        }
        entries = out;
    }

    void gotManifests(int n, const json& arr, const std::string& err)
    {
        StNode& N = nodes[n];
        N.listing = false;
        // A node that has listed its files before keeps them when one refresh is slow or fails (it is
        // busy with a download, or the network hiccuped): no error over a good list, another look soon.
        if (!err.empty() && N.state == "ready") {
            if (!N.relistArmed) {
                N.relistArmed = true;
                QTimer::singleShot(5000, loop, guarded("relist", [this, n] { nodes[n].relistArmed = false; listStorage(n); }));
            }
            changed();
            return;
        }
        if (!err.empty()) {
            // Not started yet (the host starts it a moment after Basecamp opens): say so and look again.
            N.state = "error"; N.error = err;
            storageEntries();
            changed();
            return;
        }
        N.state = "ready"; N.error.clear();
        json files = json::array();
        N.byName.clear();
        N.size.clear();
        if (arr.is_array()) {
            for (auto& m : arr) {
                if (!m.is_object()) continue;
                const std::string cid = jstr(m, "cid", "");
                if (cid.empty()) continue;
                const std::string fname = jstr(m, "filename", "");
                const int64_t size = jnum(m, "datasetSize", 0);
                N.byName[fname].push_back(cid);
                N.size[cid] = size;
                auto meta = stIndex.find(cid);
                const std::string name = !fname.empty() ? fname : meta != stIndex.end() && !meta->second.name.empty() ? meta->second.name : cid;
                files.push_back({{"cid", cid}, {"name", name}, {"size", size}, {"mime", jstr(m, "mimetype", "")},
                                 {"kind", kindOf(name, false)},
                                 {"from", meta != stIndex.end() ? meta->second.from : ""},
                                 {"at", meta != stIndex.end() ? meta->second.at : 0}});
            }
        }
        // The newest first (what this app put there carries a time), then by name.
        std::sort(files.begin(), files.end(), [](const json& a, const json& b) {
            if (a["at"].get<qint64>() != b["at"].get<qint64>()) return a["at"].get<qint64>() > b["at"].get<qint64>();
            return lower(a["name"].get<std::string>()) < lower(b["name"].get<std::string>());
        });
        N.files = files;
        if (N.peerId.empty()) learnPeer(n);
        storageEntries();
        pollStorage();
        changed();
    }

    // The node's peer ID and addresses, for linking the two nodes.
    void learnPeer(int n)
    {
        withStorage(n, [&](auto& sm) { sm.debugAsyncResult([this, n](logos::AsyncResult<StdLogosResult> ar) {
            if (!ar.ok() || !ar.value.success) return;
            json v = ar.value.value;
            if (v.is_string()) v = json::parse(v.get<std::string>(), nullptr, false);
            if (!v.is_object()) return;
            const std::string id = jstr(v, "id", "");
            json addrs = json::array();
            // Direct addresses only: not relay circuits or Mix routes, which this node can't dial.
            if (v.contains("addrs") && v["addrs"].is_array())
                for (auto& a : v["addrs"])
                    if (a.is_string() && a.get<std::string>().find("p2p-circuit") == std::string::npos
                        && a.get<std::string>().find("mix") == std::string::npos) addrs.push_back(a);
            onLoop([this, n, id, addrs] { nodes[n].peerId = id; nodes[n].addrs = addrs; linkNodes(); });
        }, kStorageCallMs); });
    }
    // With a node elsewhere too: this computer's node dials it directly. A node behind NAT can't be
    // dialled, and a holder found only through the DHT is often ignored (libstorage's download swarm,
    // fixed in logos-storage-nim #1540): a direct connection lets either fetch from the other.
    void linkNodes()
    {
        const StNode& R = nodes[kRemote];
        if (R.url.empty() || R.peerId.empty() || R.addrs.empty() || !nodes[kLocal].init) return;
        std::vector<std::string> addrs;
        for (auto& a : R.addrs) addrs.push_back(a.get<std::string>());
        const std::string peer = R.peerId;
        withStorage(kLocal, [&](auto& sm) { sm.connectAsyncResult(peer, addrs, [](logos::AsyncResult<StdLogosResult>) {}, kStorageCallMs); });
    }

    // ── storage transfers
    //   store    a file on this computer -> Storage
    //   fetch    Storage -> a file on this computer (and, with no file wanted, "add": just held there)
    //   promote  a dufs server -> Storage   (HTTP into a temp file, then upload)
    //   demote   Storage -> a dufs server   (download into a temp file, then HTTP PUT)
    //   copy     one Storage node -> the other, through this computer (download, then upload)
    // Each runs against one node (Transfer::node).
    Transfer& newStorageTransfer(int n, const std::string& kind, const std::string& name)
    {
        Transfer t;
        t.id = newId();
        t.kind = kind;
        t.name = name;
        t.node = n;
        t.started = QDateTime::currentMSecsSinceEpoch();
        transfers.push_back(t);
        return transfers.back();
    }
    void failTransfer(Transfer& t, const std::string& error)
    {
        t.state = "failed";
        t.error = error;
        if (!t.session.empty()) stSessions.erase(sessKey(t.node, t.session));
        if (t.file) { t.file->close(); delete t.file; t.file = nullptr; }
        cleanTmp(t);
        storageEntries();
        changed();
    }
    void cleanTmp(Transfer& t)
    {
        if (t.tmp.empty()) return;
        std::error_code ec;
        fs::remove_all(fs::path(t.tmp).parent_path(), ec);
    }

    // Upload a file on disk to its node; the CID arrives in uploadDone (or the poll).
    void storeFile(const std::string& id, const std::string& path)
    {
        Transfer* t = transfer(id);
        if (!t) return;
        const int n = t->node;
        t->phase = "storage";
        t->state = "running";
        t->done = 0;
        QFileInfo fi(QString::fromStdString(path));
        t->total = fi.size();
        // Manifests already named like this one: the poll must not take one of them for the new upload.
        t->before.clear();
        auto byName = nodes[n].byName.find(fi.fileName().toStdString());
        if (byName != nodes[n].byName.end()) t->before = byName->second;
        t->uploadName = fi.fileName().toStdString();
        t->started = QDateTime::currentMSecsSinceEpoch();
        withStorage(n, [&](auto& sm) { sm.uploadUrlAsyncResult(path, kChunk, stAdvertise, [this, id, n](logos::AsyncResult<StdLogosResult> ar) {
            const bool ok = ar.ok() && ar.value.success;
            const std::string sess = ok ? resStr(ar.value) : "";
            const std::string err = !ar.ok() ? "Logos Storage did not answer (" + ar.error.code + ")."
                                             : (ar.value.error.empty() ? "Logos Storage refused the file." : ar.value.error);
            onLoop([this, id, n, ok, sess, err] {
                Transfer* x = transfer(id);
                if (!x || x->state != "running") return;
                if (!ok) { failTransfer(*x, err); return; }
                x->session = sess;
                stSessions[sessKey(n, sess)] = id;
                schedulePoll();
            });
        }, kStorageCallMs); });
        changed();
    }
    // Download a CID from its node to a file on disk; done in downloadDone (or the poll).
    void fetchFile(const std::string& id, const std::string& cid, const std::string& path)
    {
        Transfer* t = transfer(id);
        if (!t) return;
        const int n = t->node;
        t->tries++;
        t->phase = "storage";
        t->state = "running";
        t->cid = cid;
        t->done = 0;
        std::error_code ec;
        fs::create_directories(fs::path(path).parent_path(), ec);
        fs::remove(path, ec);
        t->storagePath = path;
        t->started = QDateTime::currentMSecsSinceEpoch();
        if (t->kind == "add" && nodes[n].incomplete.insert(cid).second) saveStorage();
        linkNodes();
        // storage_module looks the manifest up INSIDE downloadToUrl, before it returns, and serves one
        // call at a time: a CID nobody answers for would hold every later call (an upload) until the
        // lookup gave up. So the manifest first, with the call that does not block (downloadManifest,
        // done in an event), and the download once it is here. A manifest the node has: straight on.
        if (!nodes[n].size.count(cid)) {
            // Not on this node yet: listed once its manifest is in, whole once the download ends.
            if (nodes[n].incomplete.insert(cid).second) saveStorage();
            const std::string key = sessKey(n, cid);
            auto& waiting = stManifestWait[key];
            waiting.push_back(id);
            if (waiting.size() > 1) { changed(); return; }
            withStorage(n, [&](auto& sm) { sm.downloadManifestAsyncResult(cid, false, false, [this, n, cid](logos::AsyncResult<StdLogosResult> ar) {
                const bool sent = ar.ok() && ar.value.success;
                const std::string err = !ar.ok() ? std::string() : ar.value.error;
                onLoop([this, n, cid, sent, err] { if (!sent && !err.empty()) manifestDone(n, cid, false, err); });
            }, kStorageCallMs); });
            // No event (one host build lost them): give up on the lookup after a while.
            QTimer::singleShot(kStorageFetchMs + 30000, loop, guarded("manifest wait", [this, n, cid] {
                if (stManifestWait.count(sessKey(n, cid))) manifestDone(n, cid, false, "");
            }));
            changed();
            return;
        }
        beginStorageDownload(id);
    }
    // The manifest is here (or never came): the waiting transfers start their download (or fail).
    void manifestDone(int n, const std::string& cid, bool ok, const std::string& err)
    {
        auto it = stManifestWait.find(sessKey(n, cid));
        if (it == stManifestWait.end()) return;
        std::vector<std::string> ids = it->second;
        stManifestWait.erase(it);
        for (auto& id : ids) {
            Transfer* t = transfer(id);
            if (!t || t->state != "running") continue;
            if (ok) beginStorageDownload(id);
            else retryOrFail(*t, downloadError(err));
        }
        changed();
    }
    void beginStorageDownload(const std::string& id)
    {
        Transfer* t = transfer(id);
        if (!t) return;
        const int n = t->node;
        const std::string cid = t->cid, path = t->storagePath;
        // local=false: from the network when this node lacks it. isPrivate=false. advertise=false while it
        // downloads: else the node announces itself as a holder before it has the data, and leaves a dead
        // provider in the DHT when the download fails. Announced once whole (fetched()).
        withStorage(n, [&](auto& sm) { sm.downloadToUrlAsyncResult(cid, path, false, kChunk, false, false,
            [this, id, n](logos::AsyncResult<StdLogosResult> ar) {
                const bool ok = ar.ok() && ar.value.success;
                const std::string sess = ok ? resStr(ar.value) : "";
                const std::string err = !ar.ok() ? "Logos Storage did not find it in time. Is the file's holder online?"
                                                 : downloadError(ar.value.error);
                onLoop([this, id, n, ok, sess, err] {
                    Transfer* x = transfer(id);
                    if (!x || x->state != "running") return;
                    if (!ok) { retryOrFail(*x, err); return; }
                    x->session = sess.empty() ? x->cid : sess;
                    stSessions[sessKey(n, x->session)] = id;
                    schedulePoll();
                });
            }, kStorageFetchMs); });
        changed();
    }

    // A download from another node often fails the first time and works the second: the first one
    // brings the manifest and finds the holder, then its block stream closes ("Read stream failed").
    // Seen between two logos.test nodes, 2026-10-14. So one more try, a moment later.
    void retryOrFail(Transfer& t, const std::string& error)
    {
        if (t.tries >= 2 || t.state != "running") { failTransfer(t, error); return; }
        if (!t.session.empty()) stSessions.erase(sessKey(t.node, t.session));
        t.session.clear();
        const std::string id = t.id, cid = t.cid, path = t.storagePath;
        QTimer::singleShot(3000, loop, guarded("download retry", [this, id, cid, path] {
            Transfer* x = transfer(id);
            if (x && x->state == "running") fetchFile(id, cid, path);
        }));
    }
    // libstorage says "Failed to start download" when no holder of the CID answered.
    static std::string downloadError(const std::string& e)
    {
        if (e.empty() || e.find("Failed to start download") != std::string::npos)
            return "Nobody holding this CID answered. The computer that has it must be online and reachable "
                   "(behind a home router it often isn't); try again in a few minutes.";
        return "The download failed: " + e;
    }
    void progress(int n, const json& p)
    {
        auto it = stSessions.find(sessKey(n, jstr(p, "sessionId", "")));
        if (it == stSessions.end()) return;
        Transfer* t = transfer(it->second);
        if (!t || t->phase != "storage") return;
        t->done = jnum(p, "bytes", t->done);
        const int64_t total = jnum(p, "total", 0);
        if (total > 0) t->total = total;
        changed();
    }
    void uploadDone(int n, const json& p)
    {
        auto it = stSessions.find(sessKey(n, jstr(p, "sessionId", "")));
        if (it == stSessions.end()) return;
        const std::string id = it->second;
        stSessions.erase(it);
        Transfer* t = transfer(id);
        if (!t || t->state != "running") return;
        if (!jbool(p, "success", false)) { failTransfer(*t, "Storage did not take it: " + jstr(p, "error", "unknown error")); return; }
        stored(*t, jstr(p, "cid", ""));
    }
    void stored(Transfer& t, const std::string& cid)
    {
        t.cid = cid;
        t.state = "done";
        t.done = t.total;
        // A copy keeps where the file first came from.
        if (t.kind != "copy" || !stIndex.count(cid)) stIndex[cid] = StoredMeta{t.uploadName, t.from, QDateTime::currentMSecsSinceEpoch()};
        saveStorage();
        cleanTmp(t);
        note("In " + nodeName(t.node) + ": " + t.name, "ok");
        listStorage(t.node);
        changed();
    }
    void downloadDone(int n, const json& p)
    {
        const std::string sid = jstr(p, "sessionId", "");
        if (stPreviewWait.count(sessKey(n, sid)))
            previewDone(sessKey(n, sid), jbool(p, "success", false), jstr(p, "error", ""));
        auto it = stSessions.find(sessKey(n, sid));
        if (it == stSessions.end()) return;
        const std::string id = it->second;
        stSessions.erase(it);
        Transfer* t = transfer(id);
        if (!t || t->state != "running") return;
        if (!jbool(p, "success", false)) { retryOrFail(*t, downloadError(jstr(p, "error", "unknown error"))); return; }
        fetched(*t);
    }
    void fetched(Transfer& t)
    {
        std::error_code ec;
        if (t.total <= 0) t.total = (qint64)fs::file_size(t.storagePath, ec);
        t.done = t.total;
        // Whole now: this node may say it has it.
        if (stAdvertise) {
            const std::string cid = t.cid;
            withStorage(t.node, [&](auto& sm) { sm.setAdvertiseAsyncResult(cid, true, [](logos::AsyncResult<StdLogosResult>) {}, kStorageCallMs); });
        }
        if (nodes[t.node].incomplete.erase(t.cid)) saveStorage();
        if (t.kind == "demote") { putToServer(t); return; }
        if (t.kind == "copy") {
            // Read from the one node: now into the other, under the same name (so the same CID).
            const std::string id = t.id;
            t.node = t.copyTo;
            t.copyUp = true;
            t.session.clear();
            t.from = "copied from " + (t.copyTo == kLocal ? std::string("the Storage node") : std::string("this computer's Storage"));
            storeFile(id, t.tmp);
            return;
        }
        if (t.kind == "add") {
            // Only held by the node: the file written here was the way to know it arrived.
            cleanTmp(t);
            stIndex.emplace(t.cid, StoredMeta{t.name, "added by CID", QDateTime::currentMSecsSinceEpoch()});
            saveStorage();
        } else {
            fs::rename(t.storagePath, t.local, ec);
            if (ec) { failTransfer(t, "Downloaded, but could not save to " + t.local + "."); return; }
            stIndex.emplace(t.cid, StoredMeta{t.name, "by CID", QDateTime::currentMSecsSinceEpoch()});
            saveStorage();
            cleanTmp(t);
        }
        t.state = "done";
        listStorage(t.node);
        changed();
    }
    std::string nodeName(int n) const { return n == kLocal ? "Logos Storage" : "the Storage node"; }

    // While storage transfers run: read the facts back, in case an event never arrives. An upload is
    // done when a manifest with its file name appears (one that was not there before); a download
    // when the file on disk is as big as the manifest says.
    void schedulePoll()
    {
        if (stPollArmed) return;
        stPollArmed = true;
        QTimer::singleShot(kPollMs, loop, guarded("storage poll", [this] {
            stPollArmed = false;
            std::set<int> busy;
            for (auto& t : transfers) if (t.state == "running" && t.phase == "storage") busy.insert(t.node);
            for (auto& [k, w] : stPreviewWait) busy.insert(w.node);
            for (int n : busy) listStorage(n);
        }));
    }
    void pollStorage()
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        bool pending = false;
        for (auto& t : transfers) {
            if (t.state != "running" || t.phase != "storage") continue;
            pending = true;
            StNode& N = nodes[t.node];
            if (t.uploading()) {
                auto it = N.byName.find(t.uploadName);
                std::string cid;
                if (it != N.byName.end())
                    for (auto& c : it->second)
                        if (std::find(t.before.begin(), t.before.end(), c) == t.before.end()) cid = c;
                // The same file again keeps its CID: after a while, the one with the same size.
                if (cid.empty() && it != N.byName.end() && now - t.started > 30000)
                    for (auto& c : it->second) if (N.size[c] == t.total) cid = c;
                if (!cid.empty() && !t.session.empty()) { stSessions.erase(sessKey(t.node, t.session)); stored(t, cid); continue; }
                if (now - t.started > kStorageGiveUpMs) failTransfer(t, "Storage never said the upload finished (10 min).");
            } else {
                std::error_code ec;
                auto sz = N.size.find(t.cid);
                const qint64 have = fs::exists(t.storagePath, ec) ? (qint64)fs::file_size(t.storagePath, ec) : -1;
                if (have >= 0) t.done = have;
                if (sz != N.size.end() && sz->second > 0) t.total = sz->second;
                if (sz != N.size.end() && sz->second > 0 && have == sz->second && !t.session.empty()) {
                    stSessions.erase(sessKey(t.node, t.session));
                    fetched(t);
                    continue;
                }
                if (now - t.started > kStorageGiveUpMs && have <= 0)
                    failTransfer(t, "Nobody delivered it within 10 minutes. Is the file's holder online and reachable?");
            }
        }
        // Previews: the cache file as big as the manifest says.
        std::vector<std::string> whole;
        for (auto& [key, w] : stPreviewWait) {
            pending = true;
            std::error_code ec;
            const qint64 have = fs::exists(w.part, ec) ? (qint64)fs::file_size(w.part, ec) : -1;
            if (w.size > 0 && have == w.size) whole.push_back(key);
            else if (now - w.started > kStorageGiveUpMs) previewDone(key, false, "Storage did not deliver it in time.");
        }
        for (auto& key : whole) previewDone(key, true, "");
        if (pending) schedulePoll();
    }

    // A preview of a file in Storage: the whole file into the view's cache (Storage has no ranges),
    // then an image is shown from there, text read from it.
    void startStoragePreview(const std::string& p, const json& e)
    {
        auto& pv = previews[p];
        const int n = currentNode();
        const std::string cid = jstr(e, "cid", "");
        const std::string kind = jstr(e, "kind", "");
        const qint64 size = jnum(e, "size", 0);
        if (n < 0 || cid.empty()) { pv.state = "error"; pv.error = "No CID for this file."; return; }
        if (cacheDir().empty()) { pv.state = "error"; pv.error = "The view did not register its cache folder."; return; }
        if (kind == "text" && size > kMaxStorageText) { pv.state = "error"; pv.error = "Too large to preview from Storage (over 8 MB): download it."; return; }
        const std::string ext = extOf(jstr(e, "name", ""));
        // By CID: the same bytes whichever node holds them.
        const std::string target = cacheDir() + "/storage-" + cid + (ext.empty() ? "" : "." + ext);
        std::error_code ec;
        if (fs::exists(target, ec) && (size <= 0 || (qint64)fs::file_size(target, ec) == size)) {
            showStoragePreview(p, target, kind == "image");
            return;
        }
        const std::string key = sessKey(n, cid);
        if (stPreviewWait.count(key)) { stPreviewWait[key].path = p; return; }
        fs::create_directories(cacheDir(), ec);
        StoragePreview w;
        w.path = p; w.target = target; w.part = target + ".part" + std::to_string(n); w.size = size; w.node = n;
        w.started = QDateTime::currentMSecsSinceEpoch(); w.image = kind == "image";
        fs::remove(w.part, ec);
        stPreviewWait[key] = w;
        previewJobs++;
        ensureStorage(n);
        // Only what the node holds (local=true would fail on a manifest-only file, so the network is
        // allowed), not announced: a preview is no reason to serve the file.
        withStorage(n, [&](auto& sm) { sm.downloadToUrlAsyncResult(cid, w.part, false, kChunk, false, false,
            [this, key](logos::AsyncResult<StdLogosResult> ar) {
                const bool ok = ar.ok() && ar.value.success;
                const std::string err = !ar.ok() ? std::string() : ar.value.error;
                onLoop([this, key, ok, err] {
                    // No answer within the timeout can still mean "running": the poll decides.
                    if (!ok && !err.empty()) previewDone(key, false, err);
                    else schedulePoll();
                });
            }, kStorageFetchMs); });
    }
    void previewDone(const std::string& key, bool ok, const std::string& err)
    {
        auto it = stPreviewWait.find(key);
        if (it == stPreviewWait.end()) return;
        StoragePreview w = it->second;
        stPreviewWait.erase(it);
        previewJobs = std::max(0, previewJobs - 1);
        std::error_code ec;
        if (ok) fs::rename(w.part, w.target, ec);
        if (!ok || ec) {
            fs::remove(w.part, ec);
            auto pit = previews.find(w.path);
            if (pit != previews.end()) { pit->second.state = "error"; pit->second.error = ok ? "Cannot write the preview cache." : downloadError(err.empty() ? "unknown error" : err); }
        } else showStoragePreview(w.path, w.target, w.image);
        pumpPreviews();
        pruneCache();
        changed();
    }
    void showStoragePreview(const std::string& p, const std::string& file, bool image)
    {
        auto pit = previews.find(p);
        if (pit == previews.end()) return;
        auto& x = pit->second;
        if (image) { x.state = "ready"; x.file = file; return; }
        QFile f(QString::fromStdString(file));
        if (!f.open(QIODevice::ReadOnly)) { x.state = "error"; x.error = "Cannot read the preview cache."; return; }
        QByteArray b = f.read(kTextPreviewBytes);
        if (looksBinary(b)) { x.state = "error"; x.error = "This looks like a binary file, so there is no text preview."; return; }
        x.text = QString::fromUtf8(b).toStdString();
        x.truncated = f.size() > kTextPreviewBytes;
        x.state = "ready";
    }

    // promote: the server's file into a temp file, then into Storage.
    void startPromote(Transfer& t)
    {
        Server* s = find(t.serverId);
        if (!s) { failTransfer(t, "The server was removed."); return; }
        ensurePrivateDir(storageTmp(t.id));
        t.tmp = storageTmp(t.id) + "/" + t.name;
        auto* f = new QFile(QString::fromStdString(t.tmp));
        if (!f->open(QIODevice::WriteOnly | QIODevice::Truncate)) { delete f; failTransfer(t, "Cannot write a temporary file."); return; }
        t.file = f;
        t.state = "running";
        t.phase = "http";
        QNetworkReply* r = watch(net()->get(request(*s, urlFor(*s, t.path), 120000)));
        t.reply = r;
        const std::string id = t.id;
        QObject::connect(r, &QNetworkReply::readyRead, guarded("promote read", [this, id, r] {
            Transfer* x = transfer(id);
            if (!x || !x->file) return;
            if (r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() >= 400) return;
            x->file->write(r->readAll());
        }));
        QObject::connect(r, &QNetworkReply::downloadProgress, guarded("promote progress", [this, id](qint64 got, qint64 total) {
            if (Transfer* x = transfer(id)) { x->done = got; if (total > 0) x->total = total; changed(); }
        }));
        QObject::connect(r, &QNetworkReply::finished, guarded("promote", [this, id, r] {
            r->deleteLater();
            Transfer* x = transfer(id);
            if (!x) return;
            x->reply = nullptr;
            if (x->file) { x->file->close(); delete x->file; x->file = nullptr; }
            if (x->state == "cancelled") { cleanTmp(*x); changed(); return; }
            if (r->error() != QNetworkReply::NoError) { failTransfer(*x, httpError(r)); return; }
            storeFile(id, x->tmp);
        }));
        changed();
    }
    // demote, second half: the downloaded temp file onto the server.
    void putToServer(Transfer& t)
    {
        Server* s = find(t.serverId);
        if (!s) { failTransfer(t, "The server was removed."); return; }
        auto* f = new QFile(QString::fromStdString(t.storagePath));
        if (!f->open(QIODevice::ReadOnly)) { delete f; failTransfer(t, "The downloaded file is missing."); return; }
        t.file = f;
        t.phase = "http";
        t.done = 0;
        t.total = f->size();
        QNetworkRequest req = request(*s, urlFor(*s, t.path), 120000);
        req.setHeader(QNetworkRequest::ContentLengthHeader, t.total);
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/octet-stream");
        QNetworkReply* r = watch(net()->put(req, f));
        t.reply = r;
        const std::string id = t.id;
        QObject::connect(r, &QNetworkReply::uploadProgress, guarded("demote progress", [this, id](qint64 sent, qint64 total) {
            if (Transfer* x = transfer(id)) { x->done = sent; if (total > 0) x->total = total; changed(); }
        }));
        QObject::connect(r, &QNetworkReply::finished, guarded("demote", [this, id, r] {
            r->deleteLater();
            Transfer* x = transfer(id);
            if (!x) return;
            x->reply = nullptr;
            if (x->file) { x->file->close(); delete x->file; x->file = nullptr; }
            if (x->state == "cancelled") { cleanTmp(*x); changed(); return; }
            if (r->error() != QNetworkReply::NoError) { failTransfer(*x, httpError(r)); return; }
            x->state = "done";
            x->done = x->total;
            cleanTmp(*x);
            if (Server* sv = find(x->serverId)) note("Saved " + x->name + " to " + sv->name, "ok");
            if (x->serverId == currentId && parentOf(x->path) == path && query.empty()) list();
            changed();
        }));
        changed();
    }

    // ── previews
    std::string cacheDir() const { return viewDir.empty() ? "" : viewDir + "/cache"; }
    static std::string cachePrefix(const Server& s)
    {
        return QCryptographicHash::hash(QByteArray::fromStdString(s.id), QCryptographicHash::Sha1).toHex().left(10).toStdString() + "-";
    }
    void purgeCache(const Server& s)
    {
        const std::string dir = cacheDir();
        if (dir.empty()) return;
        const std::string pre = cachePrefix(s);
        std::error_code ec;
        for (auto& e : fs::directory_iterator(dir, ec))
            if (e.path().filename().string().rfind(pre, 0) == 0) fs::remove(e.path(), ec);
    }
    // A NUL byte, or many invalid UTF-8 sequences, in the first 4 KiB means "not text".
    static bool looksBinary(const QByteArray& b)
    {
        const QByteArray head = b.left(4096);
        if (head.contains('\0')) return true;
        const QString t = QString::fromUtf8(head);
        int bad = 0;
        for (QChar c : t) if (c == QChar::ReplacementCharacter) bad++;
        return t.size() > 0 && bad * 20 > t.size();
    }

    void pruneCache()
    {
        const std::string dir = cacheDir();
        if (dir.empty()) return;
        std::error_code ec;
        std::vector<std::pair<fs::file_time_type, fs::path>> files;
        qint64 total = 0;
        for (auto& e : fs::directory_iterator(dir, ec)) {
            if (!e.is_regular_file(ec)) continue;
            total += (qint64)e.file_size(ec);
            files.push_back({e.last_write_time(ec), e.path()});
        }
        if (total <= kCacheLimit) return;
        std::sort(files.begin(), files.end());
        for (auto& [t, p] : files) {
            if (total <= kCacheLimit * 3 / 4) break;
            total -= (qint64)fs::file_size(p, ec);
            fs::remove(p, ec);
        }
    }

    const json* entryFor(const std::string& p) const
    {
        for (auto& e : entries) if (jstr(e, "path", "") == p) return &e;
        return nullptr;
    }

    void pumpPreviews()
    {
        while (previewJobs < kMaxPreviewJobs && !previewQueue.empty()) {
            std::string p = previewQueue.front();
            previewQueue.pop_front();
            startPreview(p);
        }
    }

    void startPreview(const std::string& p)
    {
        if (onStorage()) {
            const json* se = entryFor(p);
            if (!se) { previews[p].state = "error"; previews[p].error = "Not in Storage any more."; return; }
            startStoragePreview(p, *se);
            return;
        }
        Server* s = current();
        const json* e = entryFor(p);
        auto& pv = previews[p];
        if (!s || !e) { pv.state = "error"; pv.error = "Not in this folder any more."; return; }
        const std::string kind = jstr(*e, "kind", "");
        const quint64 gen = listGen;
        previewJobs++;
        if (kind == "image") {
            const std::string key = QCryptographicHash::hash(
                QByteArray::fromStdString(s->url + "|" + p + "|" + std::to_string(jnum(*e, "mtime", 0))),
                QCryptographicHash::Sha1).toHex().toStdString();
            const std::string ext = extOf(p);
            // Prefixed by the server, so removing a server can delete its cached previews.
            const std::string target = cacheDir() + "/" + cachePrefix(*s) + key + (ext.empty() ? "" : "." + ext);
            std::error_code ec;
            if (fs::exists(target, ec)) {
                previewJobs--;
                pv.state = "ready"; pv.file = target;
                return;
            }
            fs::create_directories(cacheDir(), ec);
            QNetworkReply* r = watch(net()->get(request(*s, urlFor(*s, p), 60000)));
            QObject::connect(r, &QNetworkReply::finished, guarded("image preview", [this, r, p, target, gen] {
                r->deleteLater();
                previewJobs--;
                if (gen == listGen) {
                    auto& x = previews[p];
                    if (r->error() != QNetworkReply::NoError) { x.state = "error"; x.error = httpError(r); }
                    else {
                        QFile f(QString::fromStdString(target + ".part"));
                        if (f.open(QIODevice::WriteOnly)) {
                            f.write(r->readAll()); f.close();
                            std::error_code ec2; fs::rename(target + ".part", target, ec2);
                            if (ec2) { x.state = "error"; x.error = "Cannot write the preview cache."; }
                            else { x.state = "ready"; x.file = target; }
                        } else { x.state = "error"; x.error = "Cannot write the preview cache (" + cacheDir() + ")."; }
                    }
                    changed();
                }
                pumpPreviews();
                pruneCache();
            }));
        } else {
            QNetworkRequest req = request(*s, urlFor(*s, p), 30000);
            // dufs answers 416 when the range runs past the end, so only ask for a range on big files.
            if (jnum(*e, "size", 0) > kTextPreviewBytes)
                req.setRawHeader("Range", "bytes=0-" + QByteArray::number(kTextPreviewBytes - 1));
            QNetworkReply* r = watch(net()->get(req));
            auto buf = std::make_shared<QByteArray>();
            QObject::connect(r, &QNetworkReply::readyRead, guarded("text preview read", [r, buf] {
                buf->append(r->readAll());
                if (buf->size() >= kTextPreviewBytes) r->abort();
            }));
            const qint64 size = jnum(*e, "size", 0);
            QObject::connect(r, &QNetworkReply::finished, guarded("text preview", [this, r, p, buf, gen, size] {
                r->deleteLater();
                previewJobs--;
                if (gen == listGen) {
                    auto& x = previews[p];
                    buf->append(r->readAll());
                    const bool cut = buf->size() >= kTextPreviewBytes;
                    if (r->error() != QNetworkReply::NoError && !cut) { x.state = "error"; x.error = httpError(r); }
                    else {
                        QByteArray b = buf->left(kTextPreviewBytes);
                        if (looksBinary(b)) { x.state = "error"; x.error = "This looks like a binary file, so there is no text preview."; }
                        else {
                            x.text = QString::fromUtf8(b).toStdString();
                            x.truncated = cut || size > kTextPreviewBytes;
                            x.state = "ready";
                        }
                    }
                    changed();
                }
                pumpPreviews();
            }));
        }
    }
};

// ── module API ──────────────────────────────────────────────────────────────

DufsCoreImpl::DufsCoreImpl() : d(new DufsCorePrivate(this))
{
    // A damaged servers.json must never stop the module from loading.
    try {
        d->load();
        d->loadStorage();
        // The node elsewhere was the last one open, but is no longer set: this computer's instead.
        if (d->currentId == kStorageNodeId && d->nodes[kRemote].url.empty()) d->currentId = kStorageId;
    }
    catch (const std::exception& e) { std::fprintf(stderr, "[dufs_core] load: %s\n", e.what()); d->servers.clear(); d->currentId.clear(); }
}

DufsCoreImpl::~DufsCoreImpl()
{
    delete d->nam;
    delete d;
}

void DufsCoreImpl::onContextReady()
{
    // No calls to other modules here (Basecamp 0.3 rejects them); just the first listing.
    QTimer::singleShot(0, guarded("first listing", [this] { d->list(); }));
}

std::string DufsCoreImpl::snapshot()
{
    return d->state().dump();
}

std::string DufsCoreImpl::setViewDir(const std::string& dir)
{
    std::string p = localPathFrom(dir);
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    d->viewDir = p;
    std::error_code ec;
    fs::create_directories(d->cacheDir(), ec);
    d->pruneCache();
    return d->state().dump();
}

std::string DufsCoreImpl::addServer(const std::string& name, const std::string& url, const std::string& user,
                                    const std::string& password)
{
    if (url.empty()) return json({{"ok", false}, {"error", "Enter the server address, like http://pi5.lan:5000"}}).dump();
    Server s;
    s.id = DufsCorePrivate::newId();
    s.url = DufsCorePrivate::normUrl(url);
    QUrl u(QString::fromStdString(s.url));
    if (!u.isValid() || u.host().isEmpty())
        return json({{"ok", false}, {"error", "That does not look like a server address."}}).dump();
    s.name = name.empty() ? u.host().toStdString() : name;
    s.user = user;
    s.password = password;
    d->servers.push_back(s);
    d->currentId = s.id;
    d->path = "/";
    d->query.clear();
    d->save();
    d->note("Added " + s.name, "ok");
    d->list();
    return d->state().dump();
}

std::string DufsCoreImpl::editServer(const std::string& id, const std::string& configJson)
{
    Server* s = d->find(id);
    if (!s) return json({{"ok", false}, {"error", "No such server."}}).dump();
    json c = json::parse(configJson, nullptr, false);
    if (!c.is_object()) return json({{"ok", false}, {"error", "Bad server settings."}}).dump();
    if (c.contains("name") && c["name"].is_string() && !c["name"].get<std::string>().empty()) s->name = c["name"];
    if (c.contains("url") && c["url"].is_string() && !c["url"].get<std::string>().empty()) {
        s->url = DufsCorePrivate::normUrl(c["url"]);
        s->lastPath = "/";
        if (id == d->currentId) d->path = "/";
    }
    if (c.contains("user") && c["user"].is_string()) s->user = c["user"];
    if (c.contains("password") && c["password"].is_string()) s->password = c["password"];
    d->save();
    d->note("Saved " + s->name, "ok");
    if (id == d->currentId) d->list();
    return d->state().dump();
}

std::string DufsCoreImpl::removeServer(const std::string& id)
{
    if (Server* gone = d->find(id)) d->purgeCache(*gone);
    auto& v = d->servers;
    const auto before = v.size();
    v.erase(std::remove_if(v.begin(), v.end(), [&](const Server& s) { return s.id == id; }), v.end());
    if (v.size() == before) return json({{"ok", false}, {"error", "No such server."}}).dump();
    DufsCorePrivate::dropPlace(d->pins, id, "");
    DufsCorePrivate::dropPlace(d->recent, id, "");
    if (d->currentId == id) {
        d->currentId = v.empty() ? "" : v.front().id;
        d->path = v.empty() ? "/" : normDir(v.front().lastPath);
        d->query.clear();
        d->list();
    }
    d->save();
    return d->state().dump();
}

std::string DufsCoreImpl::selectServer(const std::string& id)
{
    if (d->nodeOfServer(id) >= 0) {
        d->currentId = id;
        d->path = "/";
        d->query.clear();
        d->save();
        d->list();
        return d->state().dump();
    }
    Server* s = d->find(id);
    if (!s) return json({{"ok", false}, {"error", "No such server."}}).dump();
    d->currentId = id;
    d->path = normDir(s->lastPath);
    d->query.clear();
    d->save();
    d->list();
    return d->state().dump();
}

std::string DufsCoreImpl::openDir(const std::string& path)
{
    if (d->onStorage()) { d->query.clear(); d->list(); return d->state().dump(); }
    d->path = normDir(path);
    d->query.clear();
    if (Server* s = d->current()) { s->lastPath = d->path; d->save(); }
    d->list();
    return d->state().dump();
}

std::string DufsCoreImpl::refresh()
{
    d->list();
    return d->state().dump();
}

std::string DufsCoreImpl::search(const std::string& query)
{
    d->query = query;
    d->list();
    return d->state().dump();
}

std::string DufsCoreImpl::makeDir(const std::string& name)
{
    if (d->onStorage()) return json({{"ok", false}, {"error", "Logos Storage has no folders."}}).dump();
    if (!d->current()) return json({{"ok", false}, {"error", "Add a server first."}}).dump();
    if (name.empty() || name.find('/') != std::string::npos)
        return json({{"ok", false}, {"error", "Folder names cannot be empty or contain /."}}).dump();
    d->simpleOp("MKCOL", d->path + name, "", "Created " + name);
    return d->state().dump();
}

std::string DufsCoreImpl::removePath(const std::string& path)
{
    if (d->onStorage()) {
        const json* e = d->entryFor(path);
        if (!e) return json({{"ok", false}, {"error", "Not in Storage any more."}}).dump();
        return storageRemove(jstr(*e, "cid", ""));
    }
    if (!d->current()) return json({{"ok", false}, {"error", "Add a server first."}}).dump();
    if (path.empty() || path == "/") return json({{"ok", false}, {"error", "Refusing to delete the server root."}}).dump();
    d->simpleOp("DELETE", path, "", "Deleted " + baseName(path));
    return d->state().dump();
}

std::string DufsCoreImpl::renamePath(const std::string& path, const std::string& newName)
{
    if (d->onStorage()) return json({{"ok", false}, {"error", "A file in Storage can't be renamed: its name is part of its CID."}}).dump();
    if (!d->current()) return json({{"ok", false}, {"error", "Add a server first."}}).dump();
    if (newName.empty() || newName.find('/') != std::string::npos)
        return json({{"ok", false}, {"error", "Names cannot be empty or contain /."}}).dump();
    const bool dir = !path.empty() && path.back() == '/';
    std::string dest = parentOf(path) + newName + (dir ? "/" : "");
    d->simpleOp("MOVE", path, dest, "Renamed to " + newName);
    return d->state().dump();
}

std::string DufsCoreImpl::upload(const std::string& localPathsJson)
{
    if (d->onStorage()) return storageUpload(localPathsJson);
    Server* s = d->current();
    if (!s) return json({{"ok", false}, {"error", "Add a server first."}}).dump();
    json list = json::parse(localPathsJson, nullptr, false);
    if (list.is_string()) list = json::array({list});
    if (!list.is_array()) return json({{"ok", false}, {"error", "Nothing to upload."}}).dump();
    int added = 0;
    std::string skipped;
    for (auto& item : list) {
        if (!item.is_string()) continue;
        const std::string local = localPathFrom(item.get<std::string>());
        QFileInfo fi(QString::fromStdString(local));
        if (!fi.isFile()) { skipped = fi.fileName().toStdString(); continue; }
        Transfer t;
        t.id = DufsCorePrivate::newId();
        t.kind = "upload";
        t.name = fi.fileName().toStdString();
        t.local = local;
        t.serverId = s->id;
        t.dir = d->path;
        t.path = d->path + t.name;
        t.total = fi.size();
        d->transfers.push_back(t);
        added++;
    }
    if (!skipped.empty()) d->note("Folders are not uploaded yet (skipped " + skipped + ").", "error");
    if (!added && skipped.empty()) return json({{"ok", false}, {"error", "Nothing to upload."}}).dump();
    d->pumpUploads();
    d->changed();
    return d->state().dump();
}

std::string DufsCoreImpl::download(const std::string& path, const std::string& localPath)
{
    if (d->onStorage()) {
        const json* e = d->entryFor(path);
        if (!e) return json({{"ok", false}, {"error", "Not in Storage any more."}}).dump();
        return storageDownload(jstr(*e, "cid", ""), localPath);
    }
    Server* s = d->current();
    if (!s) return json({{"ok", false}, {"error", "Add a server first."}}).dump();
    const std::string local = localPathFrom(localPath);
    if (local.empty()) return json({{"ok", false}, {"error", "Choose where to save it."}}).dump();
    const bool dir = !path.empty() && path.back() == '/';
    Transfer t;
    t.id = DufsCorePrivate::newId();
    t.kind = "download";
    t.name = baseName(path) + (dir ? ".zip" : "");
    t.path = path;
    t.local = local;
    t.serverId = s->id;
    d->transfers.push_back(t);
    d->startDownload(d->transfers.back(), dir);
    d->changed();
    return d->state().dump();
}

std::string DufsCoreImpl::cancelTransfer(const std::string& id)
{
    Transfer* t = d->transfer(id);
    if (!t) return json({{"ok", false}, {"error", "No such transfer."}}).dump();
    if (t->state == "queued") t->state = "cancelled";
    else if (t->state == "running") {
        t->state = "cancelled";
        if (t->reply) t->reply->abort();
        // A Storage session: told to stop; its temp file goes.
        if (!t->session.empty()) {
            const std::string sess = t->session;
            d->stSessions.erase(DufsCorePrivate::sessKey(t->node, sess));
            const bool upload = t->uploading();
            if (t->phase == "storage")
                d->withStorage(t->node, [&](auto& sm) {
                    if (upload) sm.uploadCancelAsyncResult(sess, [](logos::AsyncResult<StdLogosResult>) {}, kStorageCallMs);
                    else sm.downloadCancelAsyncResult(sess, [](logos::AsyncResult<StdLogosResult>) {}, kStorageCallMs);
                });
        }
        if (t->phase != "http") { std::error_code ec; if (!t->storagePath.empty() && t->kind == "fetch") fs::remove(t->storagePath, ec); d->cleanTmp(*t); }
    }
    d->storageEntries();
    d->changed();
    return d->state().dump();
}

std::string DufsCoreImpl::retryTransfer(const std::string& id)
{
    Transfer* t = d->transfer(id);
    if (!t) return json({{"ok", false}, {"error", "No such transfer."}}).dump();
    if (t->state != "failed" && t->state != "cancelled") return json({{"ok", false}, {"error", "It is still running."}}).dump();
    if (t->reply) return json({{"ok", false}, {"error", "It is still stopping; try again in a moment."}}).dump();
    // From the start: the same file, the same target, a fresh attempt.
    t->state = "running";
    t->error.clear();
    t->done = 0;
    t->tries = 0;
    t->session.clear();
    t->started = QDateTime::currentMSecsSinceEpoch();
    const std::string tid = t->id;
    if (t->kind == "upload") { t->state = "queued"; d->pumpUploads(); }
    else if (t->kind == "download") d->startDownload(*t, !t->path.empty() && t->path.back() == '/');
    else if (t->kind == "store") { d->ensureStorage(t->node); d->storeFile(tid, t->local); }
    else if (t->kind == "promote") { d->ensureStorage(t->node); d->startPromote(*t); }
    else if (t->kind == "fetch") { d->ensureStorage(t->node); d->fetchFile(tid, t->cid, t->local + ".part"); }
    else if (t->kind == "add" || t->kind == "demote" || t->kind == "copy") {
        if (t->kind == "copy" && t->copyUp) { t->node = t->copyTo == kLocal ? kRemote : kLocal; t->copyUp = false; }
        if (t->kind == "add") t->tmp = d->storageTmp(tid) + "/data";
        ensurePrivateDir(d->storageTmp(tid));
        d->ensureStorage(t->node);
        if (t->kind == "copy") d->ensureStorage(t->copyTo);
        d->fetchFile(tid, t->cid, t->tmp);
    } else { t->state = "failed"; t->error = "This kind of transfer can't be retried."; }
    d->storageEntries();
    d->changed();
    return d->state().dump();
}

std::string DufsCoreImpl::clearTransfers()
{
    auto& v = d->transfers;
    v.erase(std::remove_if(v.begin(), v.end(), [](const Transfer& t) {
        return t.state == "done" || t.state == "failed" || t.state == "cancelled";
    }), v.end());
    return d->state().dump();
}

static std::string placeError(const std::string& serverId, const std::string& path, DufsCorePrivate* d)
{
    if (!d->find(serverId) && d->nodeOfServer(serverId) < 0) return json({{"ok", false}, {"error", "No such server."}}).dump();
    if (path.empty() || path[0] != '/') return json({{"ok", false}, {"error", "Not a path on the server."}}).dump();
    return "";
}

std::string DufsCoreImpl::pinPath(const std::string& serverId, const std::string& path)
{
    std::string err = placeError(serverId, path, d);
    if (!err.empty()) return err;
    DufsCorePrivate::dropPlace(d->pins, serverId, path);
    d->pins.push_back({serverId, path, QDateTime::currentMSecsSinceEpoch()});
    d->save();
    return d->state().dump();
}

std::string DufsCoreImpl::unpinPath(const std::string& serverId, const std::string& path)
{
    if (path.empty()) return json({{"ok", false}, {"error", "Not a path on the server."}}).dump();
    DufsCorePrivate::dropPlace(d->pins, serverId, path);
    d->save();
    return d->state().dump();
}

std::string DufsCoreImpl::touchPath(const std::string& serverId, const std::string& path)
{
    std::string err = placeError(serverId, path, d);
    if (!err.empty()) return err;
    DufsCorePrivate::dropPlace(d->recent, serverId, path);
    d->recent.insert(d->recent.begin(), {serverId, path, QDateTime::currentMSecsSinceEpoch()});
    if (d->recent.size() > kMaxRecent) d->recent.resize(kMaxRecent);
    d->save();
    return d->state().dump();
}

std::string DufsCoreImpl::forgetRecent(const std::string& serverId, const std::string& path)
{
    if (serverId.empty()) d->recent.clear();
    else if (path.empty()) return json({{"ok", false}, {"error", "Not a path on the server."}}).dump();
    else DufsCorePrivate::dropPlace(d->recent, serverId, path);
    d->save();
    return d->state().dump();
}

std::string DufsCoreImpl::preview(const std::string& path)
{
    const json* e = d->entryFor(path);
    if (!e) return json({{"ok", false}, {"error", "Not in this folder."}}).dump();
    const std::string kind = e->value("kind", "");
    auto it = d->previews.find(path);
    if (it != d->previews.end() && it->second.state != "error") return d->state().dump();
    auto& pv = d->previews[path];
    pv = Preview();
    if (kind == "image") {
        if (d->viewDir.empty()) { pv.state = "error"; pv.error = "The view did not register its cache folder."; }
        else if (e->value("size", (int64_t)0) > kMaxImagePreview) { pv.state = "error"; pv.error = "Too large to preview."; }
        else pv.state = "loading";
    } else if (kind == "text") {
        pv.state = "loading";
    } else {
        pv.state = "error"; pv.error = "No preview for this kind of file.";
    }
    if (pv.state == "loading") { d->previewQueue.push_back(path); d->pumpPreviews(); }
    d->changed();
    return d->state().dump();
}

// ── links ────────────────────────────────────────────────────────────────────
// Basecamp's sandbox turns a view's Qt.openUrlExternally of a remote address into nothing, so links
// open here: xdg-open (open on macOS), started without what Basecamp's AppImage puts in its own
// environment. Its LD_PRELOAD makes the coreutils xdg-open runs refuse to start (the link silently
// doesn't open), and its library and Qt paths would be handed to programs built against the system's.
// As foray_core does.
extern "C" char** environ;
namespace {
std::vector<std::string> browserEnv()
{
    static const char* drop[] = {"LD_PRELOAD=", "LD_LIBRARY_PATH=", "QT_PLUGIN_PATH=", "QML2_IMPORT_PATH=",
                                 "QML_IMPORT_PATH=", "APPDIR=", "APPIMAGE=", "ARGV0=", "OWD=", "__BUNDLE_REAL_EXE="};
    std::vector<std::string> out;
    for (char** v = environ; v && *v; v++) {
        bool keep = true;
        for (const char* d : drop)
            if (std::strncmp(*v, d, std::strlen(d)) == 0) keep = false;
        if (keep) out.emplace_back(*v);
    }
    return out;
}
bool openableUrl(const std::string& url)
{
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return false;
    if (url.size() > 4096) return false;
    for (unsigned char c : url)
        if (c <= 0x20 || c == 0x7f) return false;
    return true;
}
} // namespace

std::string DufsCoreImpl::openUrl(const std::string& url)
{
    if (!openableUrl(url)) return json({{"ok", false}, {"error", "Only http and https links open."}}).dump();
#ifdef __APPLE__
    std::string bin = "open";
#else
    std::string bin = "xdg-open";
#endif
    auto env = browserEnv();
    std::vector<char*> envp;
    for (auto& v : env) envp.push_back(const_cast<char*>(v.c_str()));
    envp.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    char* argv[] = {const_cast<char*>(bin.c_str()), const_cast<char*>(url.c_str()), nullptr};
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &fa, nullptr, argv, envp.data());
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return json({{"ok", false}, {"error", bin + ": " + std::strerror(rc)}}).dump();
    // It hands the link to the browser and exits; reaped so it is no zombie.
    std::thread([pid]() { ::waitpid(pid, nullptr, 0); }).detach();
    return json({{"ok", true}}).dump();
}

// ── Logos Storage ───────────────────────────────────────────────────────────

static std::string cleanCid(std::string c)
{
    while (!c.empty() && std::isspace((unsigned char)c.back())) c.pop_back();
    size_t i = 0;
    while (i < c.size() && std::isspace((unsigned char)c[i])) i++;
    c = c.substr(i);
    // A CID is base-encoded: letters and digits only (anything else would land in a path).
    if (c.empty() || c.size() > 200) return "";
    for (unsigned char ch : c) if (!std::isalnum(ch)) return "";
    return c;
}

std::string DufsCoreImpl::storageRefresh()
{
    const int n = d->activeNode();
    d->ensureStorage(n);
    d->listStorage(n);
    return d->state().dump();
}

std::string DufsCoreImpl::storageUpload(const std::string& localPathsJson)
{
    const int n = d->activeNode();
    d->ensureStorage(n);
    json list = json::parse(localPathsJson, nullptr, false);
    if (list.is_string()) list = json::array({list});
    if (!list.is_array()) return json({{"ok", false}, {"error", "Nothing to put into Storage."}}).dump();
    int added = 0;
    for (auto& item : list) {
        if (!item.is_string()) continue;
        const std::string local = localPathFrom(item.get<std::string>());
        QFileInfo fi(QString::fromStdString(local));
        if (!fi.isFile()) continue;
        Transfer& t = d->newStorageTransfer(n, "store", fi.fileName().toStdString());
        t.local = local;
        t.from = "this computer";
        const std::string id = t.id;
        d->storeFile(id, local);
        added++;
    }
    if (!added) return json({{"ok", false}, {"error", "Only files go into Storage (no folders yet)."}}).dump();
    return d->state().dump();
}

std::string DufsCoreImpl::storageDownload(const std::string& cidIn, const std::string& localPath)
{
    const std::string cid = cleanCid(cidIn);
    if (cid.empty()) return json({{"ok", false}, {"error", "That is not a CID."}}).dump();
    const std::string local = localPathFrom(localPath);
    if (local.empty()) return json({{"ok", false}, {"error", "Choose where to save it."}}).dump();
    if (d->storageBusy(cid, d->activeNode())) return json({{"ok", false}, {"error", "That file is already on its way."}}).dump();
    const int n = d->activeNode();
    d->ensureStorage(n);
    Transfer& t = d->newStorageTransfer(n, "fetch", baseName(local));
    t.local = local;
    const std::string id = t.id;
    d->fetchFile(id, cid, local + ".part");
    return d->state().dump();
}

std::string DufsCoreImpl::storageAdd(const std::string& cidIn)
{
    const std::string cid = cleanCid(cidIn);
    if (cid.empty()) return json({{"ok", false}, {"error", "That is not a CID. It looks like zDvZ… or bafy…"}}).dump();
    if (d->storageBusy(cid, d->activeNode())) return json({{"ok", false}, {"error", "That file is already on its way."}}).dump();
    const int n = d->activeNode();
    d->ensureStorage(n);
    Transfer& t = d->newStorageTransfer(n, "add", cid.substr(0, 12) + "…");
    const std::string id = t.id;
    ensurePrivateDir(d->storageTmp(id));
    t.tmp = d->storageTmp(id) + "/data";
    d->fetchFile(id, cid, t.tmp);
    return d->state().dump();
}

std::string DufsCoreImpl::storageCopy(const std::string& cidIn, const std::string& toStorageId)
{
    const std::string cid = cleanCid(cidIn);
    if (cid.empty()) return json({{"ok", false}, {"error", "That is not a CID."}}).dump();
    const int from = d->activeNode(), to = d->nodeOfServer(toStorageId);
    if (to < 0) return json({{"ok", false}, {"error", "No such Storage node."}}).dump();
    if (to == from) return json({{"ok", false}, {"error", "It is already there."}}).dump();
    if (d->nodes[from].incomplete.count(cid)) return json({{"ok", false}, {"error", "Its data hasn't arrived here yet."}}).dump();
    if (d->storageBusy(cid, to)) return json({{"ok", false}, {"error", "That file is already on its way."}}).dump();
    std::string name = cid;
    for (auto& f : d->nodes[from].files) if (jstr(f, "cid", "") == cid && !jstr(f, "name", "").empty()) name = jstr(f, "name", "");
    if (name.find('/') != std::string::npos) name = baseName(name);
    d->ensureStorage(from);
    d->ensureStorage(to);
    // Through this computer: read from the one node into a temp file under the file's name (the CID
    // includes it), then upload that into the other. No peer-to-peer path between the nodes needed.
    Transfer& t = d->newStorageTransfer(from, "copy", name);
    t.copyTo = to;
    const std::string id = t.id;
    ensurePrivateDir(d->storageTmp(id));
    t.tmp = d->storageTmp(id) + "/" + name;
    d->fetchFile(id, cid, t.tmp);
    return d->state().dump();
}

std::string DufsCoreImpl::storageRemove(const std::string& cidIn)
{
    const std::string cid = cleanCid(cidIn);
    if (cid.empty()) return json({{"ok", false}, {"error", "That is not a CID."}}).dump();
    const int n = d->activeNode();
    d->ensureStorage(n);
    d->withStorage(n, [&](auto& sm) { sm.removeAsyncResult(cid, [this, cid, n](logos::AsyncResult<StdLogosResult> ar) {
        const bool ok = ar.ok() && ar.value.success;
        const std::string err = !ar.ok() ? "Logos Storage did not answer." : ar.value.error;
        d->onLoop([this, ok, err, cid, n] {
            if (!ok) { d->note("Could not remove it from Storage: " + err, "error"); d->changed(); return; }
            if (d->nodes[n].incomplete.erase(cid)) d->saveStorage();
            d->note("Removed from " + d->nodeName(n), "ok");
            d->listStorage(n);
        });
    }, kStorageCallMs); });
    return d->state().dump();
}

std::string DufsCoreImpl::sendToStorage(const std::string& serverId, const std::string& path, const std::string& storageId)
{
    const int n = storageId.empty() ? kLocal : d->nodeOfServer(storageId);
    if (n < 0) return json({{"ok", false}, {"error", "No such Storage node."}}).dump();
    Server* s = d->find(serverId);
    if (!s) return json({{"ok", false}, {"error", "No such server."}}).dump();
    if (path.empty() || path[0] != '/') return json({{"ok", false}, {"error", "Not a path on the server."}}).dump();
    if (path.back() == '/') return json({{"ok", false}, {"error", "Only files go into Storage (no folders yet)."}}).dump();
    d->ensureStorage(n);
    Transfer& t = d->newStorageTransfer(n, "promote", baseName(path));
    t.serverId = serverId;
    t.path = path;
    t.from = s->name + ":" + path;
    d->startPromote(t);
    return d->state().dump();
}

std::string DufsCoreImpl::saveToServer(const std::string& cidIn, const std::string& serverId, const std::string& dir)
{
    const std::string cid = cleanCid(cidIn);
    if (cid.empty()) return json({{"ok", false}, {"error", "That is not a CID."}}).dump();
    Server* s = d->find(serverId);
    if (!s) return json({{"ok", false}, {"error", "No such server."}}).dump();
    if (d->storageBusy(cid, d->activeNode())) return json({{"ok", false}, {"error", "That file is already on its way."}}).dump();
    // The file's name in Storage, else the CID.
    std::string name = cid;
    const int n = d->activeNode();
    for (auto& f : d->nodes[n].files) if (jstr(f, "cid", "") == cid && !jstr(f, "name", "").empty()) name = jstr(f, "name", "");
    if (name.find('/') != std::string::npos) name = baseName(name);
    d->ensureStorage(n);
    Transfer& t = d->newStorageTransfer(n, "demote", name);
    t.serverId = serverId;
    t.path = normDir(dir) + name;
    const std::string id = t.id;
    ensurePrivateDir(d->storageTmp(id));
    t.tmp = d->storageTmp(id) + "/" + name;
    d->fetchFile(id, cid, t.tmp);
    return d->state().dump();
}

std::string DufsCoreImpl::storageSettings(const std::string& settingsJson)
{
    json s = json::parse(settingsJson, nullptr, false);
    if (!s.is_object()) return json({{"ok", false}, {"error", "Bad settings."}}).dump();
    if (s.contains("advertise") && s["advertise"].is_boolean()) d->stAdvertise = s["advertise"].get<bool>();
    // "node": "" = this computer's Storage node, else a node's REST url (through storage_gateway).
    if (s.contains("node") && s["node"].is_string()) {
        std::string node = s["node"].get<std::string>();
        node.erase(0, node.find_first_not_of(" \t"));
        while (!node.empty() && (node.back() == ' ' || node.back() == '/')) node.pop_back();
        if (!node.empty() && node.rfind("http://", 0) != 0)
            return json({{"ok", false}, {"error", "A Storage node's address starts with http:// (over your VPN or mesh)."}}).dump();
        auto& R = d->nodes[kRemote];
        if (node != R.url) {
            // Another node (or none): its files are listed afresh. Transfers already running finish
            // against the gateway as it was.
            const bool wasHere = d->currentId == kStorageNodeId;
            R.url = node;
            R.init = false;
            R.state = "off";
            R.error.clear();
            R.files = json::array();
            R.byName.clear();
            R.size.clear();
            R.incomplete.clear();
            R.peerId.clear();
            R.addrs = json::array();
            d->saveStorage();
            if (!node.empty()) {
                d->ensureStorage(kRemote);
                if (wasHere) d->list();
            } else if (wasHere) {
                // The node is gone: back to this computer's.
                d->currentId = kStorageId;
                d->list();
            }
        }
    }
    d->saveStorage();
    d->changed();
    return d->state().dump();
}
