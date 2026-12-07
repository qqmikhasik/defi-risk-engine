/// @file
/// @brief FR-MODE-01, FR-DATA-06. Раздельные сетевой сбор и автономный backtest.
#include "history_archive.hpp"
#include "aave_run.hpp"
#include "bulk_history.hpp"
#include "checkpoint_journal.hpp"
#include "history_period.hpp"
#include "history_prefetch.hpp"
#include "history_store.hpp"
#include "network_run.hpp"
#include "run_backtest.hpp"

#include <cerrno>
#include <charconv>
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>

namespace defi_risk {
namespace {
std::uint64_t number(const std::string& text) {
    std::uint64_t n{};
    const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    if (ec != std::errc{} || p != text.data() + text.size())
        throw std::invalid_argument("Некорректная высота в архиве");
    return n;
}
int execute_history(const RunSettings& settings, EthereumRpc& rpc, std::uint64_t first, std::uint64_t last,
                    const std::string& version, const std::string& digest) {
    auto run = settings;
    run.historical_blocks.emplace(first, last);
    if (is_aave_market(run.market))
        return run_aave_history(run, rpc, first, last, version, digest);
    return run_morpho_history(run, rpc, first, last, version, digest);
}
void identify(HistoryStore& store, const RunSettings& s) {
    store.identify("format", "ethereum-history-v1");
    store.identify("chain", "1");
    store.identify("market", s.market);
    store.identify("begin", std::to_string(s.period->begin));
    store.identify("end", std::to_string(s.period->end));
}
std::string hex_height(std::uint64_t n) {
    char buffer[16];
    const auto result = std::to_chars(buffer, buffer + sizeof buffer, n, 16);
    return "0x" + std::string(buffer, result.ptr);
}
void prime_boundaries(EthereumRpc& rpc, const HistoryRange& range) {
    for (const auto n : {range.first.number - 1, range.first.number, range.last.number, range.after.number})
        rpc.request("eth_getBlockByNumber", "[" + json_string(hex_height(n)) + ",false]");
    if (JsonDocument(rpc.request("eth_chainId", "[]")).text("$") != "0x1")
        throw std::invalid_argument("Выбран другой блокчейн");
}
std::string manifest_field(const std::map<std::string, std::string>& fields, const std::string& name) {
    auto i = fields.find(name);
    if (i == fields.end())
        throw std::invalid_argument("В манифесте архива нет " + name);
    return i->second;
}
struct VerifiedManifest {
    std::filesystem::path file;
    std::string version;
    std::string digest;
};

VerifiedManifest open_manifest(const std::filesystem::path& manifest) {
    const auto fields = read_fields(manifest);
    if (manifest_field(fields, "schema") != "3")
        throw std::invalid_argument("Для выбранных дат подготовьте архив командой --prepare-history");
    const std::filesystem::path basename = manifest_field(fields, "file");
    if (basename != basename.filename() || basename == "." || basename == "..")
        throw std::invalid_argument("Имя SQLite в манифесте должно относиться к его каталогу");
    const auto file = manifest.parent_path() / basename;
    const auto actual = history_file_digest(file);
    const auto expected = manifest_field(fields, "sha256");
    if (actual != expected)
        throw std::invalid_argument(file.string() + ": ожидаемый SHA-256 " + expected + ", фактический " +
                                    actual);
    const auto version = manifest_field(fields, "version");
    if (version != "ethereum-history-v1-" + actual)
        throw std::invalid_argument("Версия архива не соответствует содержимому");
    return {file, version, actual};
}

std::filesystem::path capture_dir(const std::filesystem::path& manifest) {
    auto name = manifest.string() + ".collect-XXXXXX";
    if (!::mkdtemp(name.data()))
        throw std::runtime_error("Не удалось создать каталог журнала сбора");
    return name;
}
void publish(const std::filesystem::path& manifest, const std::filesystem::path& file,
             const std::string& digest) {
    auto tmp = manifest.string() + ".publishing-XXXXXX";
    const int fd = ::mkstemp(tmp.data());
    if (fd < 0)
        throw std::runtime_error("Не удалось создать временный манифест");
    const auto content = "schema=3\nversion=ethereum-history-v1-" + digest +
                         "\nfile=" + file.filename().string() + "\nsha256=" + digest + "\n";
    std::size_t written = 0;
    try {
        while (written < content.size()) {
            auto n = ::write(fd, content.data() + written, content.size() - written);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                throw std::runtime_error("Не удалось записать манифест");
            written += static_cast<std::size_t>(n);
        }
        if (::fsync(fd) != 0 || ::link(tmp.c_str(), manifest.c_str()) != 0)
            throw std::runtime_error("Не удалось опубликовать манифест без перезаписи");
    } catch (...) {
        ::close(fd);
        ::unlink(tmp.c_str());
        throw;
    }
    ::close(fd);
    ::unlink(tmp.c_str());
}
}

int prepare_history(const std::filesystem::path& config, const std::filesystem::path& reuse, bool partial) {
    auto settings = read_settings(config);
    if (settings.mode != "backtest" || !settings.period || settings.rpc.empty())
        throw std::invalid_argument("Для сбора задайте backtest, rpc, start_date и end_date");
    if (std::filesystem::exists(settings.dataset)) {
        throw std::invalid_argument(
            "Манифест уже существует. Запустите --config для повтора или задайте новый dataset для сбора.");
    }
    const auto dir = settings.dataset.parent_path();
    if (!dir.empty())
        std::filesystem::create_directories(dir);
    const std::filesystem::path file = settings.dataset.string() + ".rpc.sqlite";
    require_distinct_paths(file, config);
    require_distinct_paths(file, settings.journal);
    const std::filesystem::path lock = settings.dataset.string() + ".lock";
    require_distinct_paths(lock, config);
    require_distinct_paths(lock, settings.journal);
    std::unique_ptr<SourceLease> prior_lease;
    std::unique_ptr<HistoryStore> prior;
    if (!reuse.empty()) {
        auto source = reuse;
        if (partial) {
            constexpr std::string_view suffix = ".rpc.sqlite";
            const auto name = source.string();
            if (!name.ends_with(suffix) || !std::filesystem::is_regular_file(source))
                throw std::invalid_argument("Для --reuse-cache укажите существующий кеш .rpc.sqlite");
            require_distinct_paths(source, file);
            auto input_lock = name.substr(0, name.size() - suffix.size()) + ".lock";
            require_distinct_paths(input_lock, config);
            require_distinct_paths(input_lock, settings.journal);
            prior_lease = std::make_unique<SourceLease>(input_lock);
            if (std::filesystem::exists(name + "-journal") || std::filesystem::exists(name + "-wal"))
                throw std::invalid_argument(
                    "Незавершённая транзакция SQLite. Возобновите исходный сбор и завершите его Ctrl+C");
        } else {
            source = open_manifest(reuse).file;
        }
        require_distinct_paths(source, file);
        require_distinct_paths(source, settings.journal);
        require_distinct_paths(reuse, settings.journal);
        prior = std::make_unique<HistoryStore>(source, false);
        prior->identify("format", "ethereum-history-v1");
        prior->identify("chain", "1");
        prior->identify("market", settings.market);
        if (!partial)
            prior->identify("complete", "1");
    }
    SourceLease lease(lock);
    if (std::filesystem::exists(settings.dataset))
        throw std::invalid_argument("Манифест уже опубликован другим процессом");
    struct stat lock_info{};
    if (::fstat(lease.fd(), &lock_info) != 0 || lock_info.st_size != 0)
        throw std::invalid_argument("Файл блокировки занят посторонними данными");
    auto net = archive_endpoints(settings.rpc);
    const auto range = locate_history(net, *settings.period);
    if (range.first.number == 0)
        throw std::invalid_argument("Нет исходного блока перед началом периода");
    std::cerr << "Сбор истории на блоках " << range.first.number << "–" << range.last.number
              << ". Кеш: " << file << '\n';
    {
        HistoryStore db(file, true);
        identify(db, settings);
        db.identify("first", std::to_string(range.first.number));
        db.identify("last", std::to_string(range.last.number));
        db.identify("first_hash", range.first.hash);
        db.identify("last_hash", range.last.hash);
        std::unique_ptr<BulkHistory> bulk;
        HistoryPrefetch prefetch(net, range.first.number, range.last.number);
        EthereumRpc source([&](auto m, auto p) { return prefetch.request(m, p); },
                           [&](const auto& calls) { return prefetch.batch(calls); });
        HistoryGasSource gas;
        gas.observe_header = [&](auto n, auto raw) {
            prefetch.observe(n, raw);
            if (bulk)
                bulk->observe_header(n, raw);
        };
        if (settings.bulk_history) {
            bulk = std::make_unique<BulkHistory>(net, range.first.number, range.last.number);
            gas.read = [&](auto params) { return bulk->read("eth_getBlockByHash", params); };
        }
        auto rpc = db.reader(&source, prior.get(), std::move(gas));
        try {
            prime_boundaries(rpc, range);
            check_history_market(rpc, range, settings.market);
            const auto work = capture_dir(settings.dataset);
            settings.journal = work / "decisions.jsonl.gz";
            settings.rpc.clear();
            std::cerr << "Журнал проверки при сборе: " << settings.journal << '\n';
            const auto status =
                execute_history(settings, rpc, range.first.number, range.last.number, "history-collect", "-");
            db.flush();
            if (status != 0 || stop_requested())
                throw std::runtime_error("Сбор прерван. Повторите --prepare-history с тем же конфигом.");
            auto archived = db.reader(nullptr);
            verify_history_chain(archived, range, *settings.period);
            const auto captured_journal = settings.journal;
            settings.journal = work / "offline-check.jsonl.gz";
            const auto replay = execute_history(settings, archived, range.first.number, range.last.number,
                                                "history-collect", "-");
            db.check_offline_reads();
            if (replay != 0 || stop_requested())
                throw std::runtime_error("Автономная проверка не завершена");
            if (history_file_digest(captured_journal) != history_file_digest(settings.journal))
                throw std::runtime_error("Решения автономного прогона отличаются от журнала сбора");
            db.identify("complete", "1");
        } catch (...) {
            db.flush();
            throw;
        }
        std::cerr << "Запросов движка закрыто предварительным пакетом на том же блоке: " << prefetch.hits()
                  << '\n';
        std::cerr << "Новых чтений Ethereum: " << db.downloads()
                  << ", повторно использовано из другого набора: " << db.reused() << '\n';
    }
    const auto digest = history_file_digest(file);
    publish(settings.dataset, file, digest);
    lease.finish();
    std::cout << "Манифест " << settings.dataset << ", SHA-256 " << digest << "\n";
    return 0;
}

int run_history(const RunSettings& s) {
    if (!s.period)
        throw std::invalid_argument("Для исторического архива укажите start_date и end_date");
    const auto [file, version, actual] = open_manifest(s.dataset);
    require_distinct_paths(file, s.journal);
    HistoryStore db(file, false);
    identify(db, s);
    db.identify("complete", "1");
    auto rpc = db.reader(nullptr);
    const auto status =
        execute_history(s, rpc, number(db.meta("first")), number(db.meta("last")), version, actual);
    db.check_offline_reads();
    return status;
}
}
