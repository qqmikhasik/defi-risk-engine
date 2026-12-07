/// @file
/// @brief Восстановление подтверждённых событий на закреплённых входах (FR-MODE-08).
#include "checkpoint_journal.hpp"

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

// Публичный ABI системных SQLite и zlib, как при чтении наборов и записи журналов.
/// @cond SYSTEM_ABI
extern "C" {
struct sqlite3_stmt;
int sqlite3_open_v2(const char*, sqlite3**, int, const char*);
int sqlite3_close(sqlite3*);
const char* sqlite3_errmsg(sqlite3*);
int sqlite3_exec(sqlite3*, const char*, int (*)(void*, int, char**, char**), void*, char**);
int sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
int sqlite3_bind_text(sqlite3_stmt*, int, const char*, int, void (*)(void*));
int sqlite3_step(sqlite3_stmt*);
const unsigned char* sqlite3_column_text(sqlite3_stmt*, int);
int sqlite3_column_bytes(sqlite3_stmt*, int);
int sqlite3_finalize(sqlite3_stmt*);
struct gzFile_s;
gzFile_s* gzdopen(int, const char*);
int gzwrite(gzFile_s*, const void*, unsigned);
int gzclose(gzFile_s*);
}
/// @endcond

namespace defi_risk {
namespace {
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
constexpr int kRow = 100, kDone = 101;

void require_sql(sqlite3* db, int actual, int expected = 0) {
    if (actual != expected)
        throw std::runtime_error(std::string("Точка восстановления SQLite: ") + sqlite3_errmsg(db));
}
Statement prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* raw{};
    require_sql(db, sqlite3_prepare_v2(db, sql, -1, &raw, nullptr));
    return Statement(raw, sqlite3_finalize);
}
void insert(sqlite3* db, const std::string& line) {
    if (line.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("Слишком длинная запись журнала");
    auto stmt = prepare(db, "INSERT INTO records(line) VALUES (?)");
    require_sql(db, sqlite3_bind_text(stmt.get(), 1, line.data(), static_cast<int>(line.size()), nullptr));
    require_sql(db, sqlite3_step(stmt.get()), kDone);
}

void member(int fd, const std::string& line) {
    gzFile_s* file = gzdopen(fd, "wb");
    if (!file) {
        close(fd);
        throw std::runtime_error("Не удалось открыть поток gzip");
    }
    bool ok = line.size() < static_cast<std::size_t>(std::numeric_limits<int>::max()) &&
              gzwrite(file, line.data(), static_cast<unsigned>(line.size())) == static_cast<int>(line.size()) &&
              gzwrite(file, "\n", 1) == 1;
    if (gzclose(file) != 0 || !ok)
        throw std::runtime_error("Ошибка записи подтверждённой строки gzip");
}

void rebuild(const std::filesystem::path& path, const std::deque<std::string>& records, bool recovering) {
    auto pattern = path.string() + ".recover-XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int fd = mkstemp(name.data());
    if (fd < 0) throw std::runtime_error("Не удалось подготовить восстановленный журнал");
    try {
        for (const auto& line : records) {
            const int duplicate = dup(fd);
            if (duplicate < 0) throw std::runtime_error("Не удалось открыть журнал для записи");
            member(duplicate, line);
        }
        if (recovering && std::filesystem::exists(path)) {
            if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path)))
                throw std::invalid_argument("Для восстановления требуется обычный файл журнала");
            std::ifstream original(path, std::ios::binary), rebuilt(name.data(), std::ios::binary);
            if (!original || !rebuilt) throw std::runtime_error("Не удалось прочесть копии журнала");
            using Bytes = std::istreambuf_iterator<char>;
            if (!std::equal(Bytes(original), Bytes(), Bytes(rebuilt), Bytes())) {
                const auto backup = std::string(name.data()) + ".damaged";
                if (link(path.c_str(), backup.c_str()) < 0)
                    throw std::runtime_error("Не удалось сохранить исходную копию журнала");
            }
        }
        if (fsync(fd) < 0 || rename(name.data(), path.c_str()) < 0)
            throw std::runtime_error("Не удалось заменить восстановленный журнал");
    } catch (...) {
        close(fd);
        unlink(name.data());
        throw;
    }
    close(fd);
}
}  // namespace

SourceLease::SourceLease(std::filesystem::path path) : path_(std::move(path)) {
    if (path_.empty()) return;
    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (fd_ < 0) throw std::runtime_error("Не удалось открыть сетевую контрольную точку");
    struct stat current{};
    if (::flock(fd_, LOCK_EX | LOCK_NB) < 0 || !owns_name() || ::fstat(fd_, &current) < 0 ||
        !S_ISREG(current.st_mode) || current.st_nlink != 1) {
        ::close(fd_);
        throw std::invalid_argument("Сетевую точку уже использует другой процесс или файл недопустим");
    }
}

SourceLease::~SourceLease() {
    if (fd_ >= 0) {
        struct stat file{};
        if (::fstat(fd_, &file) == 0 && file.st_size == 0 && owns_name()) ::unlink(path_.c_str());
        ::close(fd_);
    }
}

bool SourceLease::owns_name() const {
    struct stat file{}, named{};
    return ::fstat(fd_, &file) == 0 && ::lstat(path_.c_str(), &named) == 0 &&
           file.st_dev == named.st_dev && file.st_ino == named.st_ino;
}

void SourceLease::finish() {
    if (!owns_name() || ::unlink(path_.c_str()) != 0)
        throw std::runtime_error("Не удалось завершить сетевую контрольную точку");
}

CheckpointJournal::CheckpointJournal(const std::filesystem::path& journal, const std::string& header)
    : journal_(journal), checkpoint_(journal.string() + ".checkpoint.sqlite") {
    lock_ = open(checkpoint_.c_str(), O_CLOEXEC | O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (lock_ < 0) throw std::invalid_argument("Не удалось открыть точку восстановления " + checkpoint_.string());
    try {
        struct stat info{}, named{};
        if (flock(lock_, LOCK_EX | LOCK_NB) < 0)
            throw std::invalid_argument("Журнал уже использует другой процесс");
        if (fstat(lock_, &info) < 0 || lstat(checkpoint_.c_str(), &named) < 0 ||
            info.st_dev != named.st_dev || info.st_ino != named.st_ino ||
            !S_ISREG(info.st_mode) || info.st_nlink != 1)
            throw std::invalid_argument("Требуется обычный отдельный файл контрольной точки");
        const bool fresh = info.st_size == 0;
        if (sqlite3_open_v2(checkpoint_.c_str(), &database_, 2 | 0x01000000, nullptr) != 0)
            throw std::runtime_error("Не удалось открыть базу точки восстановления");
        require_sql(database_, sqlite3_exec(database_, "PRAGMA trusted_schema=OFF", nullptr, nullptr, nullptr));
        if (fresh) {
            require_sql(database_, sqlite3_exec(database_,
                "BEGIN IMMEDIATE; PRAGMA application_id=1146242353; "
                "CREATE TABLE records(id INTEGER PRIMARY KEY,line TEXT NOT NULL); COMMIT", nullptr, nullptr, nullptr));
        } else {
            auto id = prepare(database_, "PRAGMA application_id");
            require_sql(database_, sqlite3_step(id.get()), kRow);
            if (std::string(reinterpret_cast<const char*>(sqlite3_column_text(id.get(), 0))) != "1146242353")
                throw std::invalid_argument("Файл контрольной точки не принадлежит программе");
        }
        {
            auto rows = prepare(database_, "SELECT line FROM records ORDER BY id");
            int rc;
            while ((rc = sqlite3_step(rows.get())) == kRow) {
                const auto* raw = sqlite3_column_text(rows.get(), 0);
                if (!raw) throw std::runtime_error("Повреждена запись контрольной точки");
                confirmed_.emplace_back(reinterpret_cast<const char*>(raw), sqlite3_column_bytes(rows.get(), 0));
            }
            require_sql(database_, rc, kDone);
        }
        if (confirmed_.empty()) {
            insert(database_, header);
            confirmed_.push_back(header);
        } else if (confirmed_.front() != header) {
            throw std::invalid_argument("Версия, данные или настройки не совпадают с незавершённым прогоном");
        }
        rebuild(journal_, confirmed_, !fresh);
        confirmed_.pop_front();
    } catch (...) {
        if (database_) sqlite3_close(database_);
        close(lock_);
        throw;
    }
}

CheckpointJournal::~CheckpointJournal() {
    if (database_) sqlite3_close(database_);
    if (lock_ >= 0) close(lock_);
}
bool CheckpointJournal::restoring() const { return !confirmed_.empty(); }

void CheckpointJournal::append(const std::string& line) {
    if (restoring()) {
        if (line != confirmed_.front())
            throw std::invalid_argument("Повтор события расходится с подтверждённой контрольной точкой");
        confirmed_.pop_front();
        return;
    }
    insert(database_, line);
    const int fd = open(journal_.c_str(), O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error("Не удалось продолжить журнал gzip");
    member(fd, line);
}

void CheckpointJournal::finish() {
    if (restoring()) throw std::runtime_error("Источник завершился до подтверждённой контрольной точки");
    require_sql(database_, sqlite3_close(database_));
    database_ = nullptr;
    if (unlink(checkpoint_.c_str()) != 0) throw std::runtime_error("Не удалось убрать завершённую точку");
}
}  // namespace defi_risk
