/// @file
/// @brief FR-MODE-02/03, FR-EXEC-04. Канал тестовой фикстуры для проверки решений и журнала.
#include "morpho_stream.hpp"
#include "run_backtest.hpp"
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <poll.h>
#include <stdexcept>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
namespace defi_risk {
namespace {
std::vector<std::string> split(std::string_view input, char separator) {
    std::vector<std::string> result;
    for (;;) {
        const auto boundary = input.find(separator);
        result.emplace_back(input.substr(0, boundary));
        if (boundary == std::string_view::npos) {
            return result;
        }
        input.remove_prefix(boundary + 1);
    }
}

}  // namespace

struct MorphoStream::State {
    State(const std::filesystem::path& recording, const std::filesystem::path& journal, int lease) {
        const char* script = std::getenv("DRE_FIXTURE_SOURCE");
        if (!script) throw std::invalid_argument("Тестовый источник Morpho не задан");
        std::vector<std::string> args{DRE_FIXTURE_PYTHON, "-B", script};
        if (const auto* flag = std::getenv("DRE_FIXTURE_FLAG"); flag && *flag)
            args.emplace_back(flag);
        if (std::getenv("DRE_FIXTURE_RECORD")) {
            if (!recording.empty()) args.insert(args.end(), {"--record", recording.string()});
            args.insert(args.end(), {"--checkpoint", journal.string() + ".source.sqlite",
                                     "--lease-fd", std::to_string(lease)});
        }
        std::vector<char*> argv;
        for (auto& arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        const auto owner = getpid();
        int channel[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel) != 0)
            throw std::runtime_error("Не удалось открыть канал фикстуры");
        child_ = fork();
        if (child_ == 0) {
            if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != owner) _exit(127);
            ::close(channel[0]);
            if (::dup2(channel[1], STDIN_FILENO) < 0 || ::dup2(channel[1], STDOUT_FILENO) < 0)
                _exit(127);
            ::close(channel[1]);
            ::execv(argv.front(), argv.data());
            _exit(127);
        }
        ::close(channel[1]);
        if (child_ < 0) {
            ::close(channel[0]);
            throw std::runtime_error("Не удалось запустить фикстуру");
        }
        channel_ = channel[0];
    }

    ~State() { stop(); }

    void stop() {
        if (child_ <= 0) return;
        ::shutdown(channel_, SHUT_WR);
        // При остановке между запросами источник сначала получает EOF и дописывает SHA-256.
        for (int attempt = 0; attempt < 15; ++attempt) {
            const auto done = ::waitpid(child_, nullptr, WNOHANG);
            if (done == child_ || (done < 0 && errno == ECHILD)) {
                ::close(channel_);
                child_ = -1;
                return;
            }
            ::poll(nullptr, 0, 20);
        }
        ::kill(child_, SIGTERM);
        ::close(channel_);
        while (::waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
        child_ = -1;
    }

    void finish() {
        // После ответа на последний запрос дочерний процесс ждёт строку или EOF.
        // Дожидаемся закрытия файла записи до того, как CLI сообщит об успехе.
        ::shutdown(channel_, SHUT_WR);
        int status{};
        pid_t done;
        do { done = ::waitpid(child_, &status, 0); } while (done < 0 && errno == EINTR);
        ::close(channel_);
        channel_ = -1;
        child_ = -1;
        if (done < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            throw std::runtime_error("Источник Ethereum не подтвердил завершение записи");
    }

    State(const State&) = delete;
    State& operator=(const State&) = delete;

    std::vector<std::string> request(const std::vector<std::string>& words, bool stoppable = true) {
        std::string message;
        for (const auto& word : words) {
            if (word.find_first_of("\t\r\n") != std::string::npos) {
                throw std::invalid_argument("В запросе источника обнаружен разделитель строки");
            }
            if (!message.empty()) {
                message += '\t';
            }
            message += word;
        }
        message += '\n';
        std::size_t offset = 0;
        while (offset < message.size()) {
            const auto wrote = ::send(channel_, message.data() + offset, message.size() - offset,
                                      MSG_NOSIGNAL);
            if (wrote > 0) {
                offset += static_cast<std::size_t>(wrote);
            } else if (wrote == 0 || errno != EINTR) {
                throw std::runtime_error("Не удалось передать запрос источнику Ethereum");
            }
        }
        return split(read_line(stoppable), '\t');
    }

private:
    std::string read_line(bool stoppable) {
        for (;;) {
            const auto boundary = buffer_.find('\n');
            if (boundary != std::string::npos) {
                std::string line = buffer_.substr(0, boundary);
                buffer_.erase(0, boundary + 1);
                return line;
            }
            if (stoppable && stop_requested()) {
                throw MorphoStopped{};
            }
            pollfd waiting{channel_, POLLIN, 0};
            const int ready = ::poll(&waiting, 1, 100);
            if (ready == 0 || (ready == -1 && errno == EINTR)) {
                continue;
            }
            if (ready == -1) {
                throw std::runtime_error("Не удалось дождаться ответа источника Ethereum");
            }
            char incoming[2048];
            const auto count = ::recv(channel_, incoming, sizeof(incoming), 0);
            if (count > 0) {
                buffer_.append(incoming, static_cast<std::size_t>(count));
                if (buffer_.size() > 1'048'576) {
                    throw std::runtime_error("Ответ источника Ethereum слишком велик");
                }
            } else if (count == 0 || errno != EINTR) {
                if (stoppable && stop_requested()) {
                    throw MorphoStopped{};
                }
                throw std::runtime_error("Источник Ethereum завершился без ответа");
            }
        }
    }

    int channel_{-1};
    pid_t child_{-1};
    std::string buffer_;
};

MorphoStream::MorphoStream(const std::filesystem::path& recording, bool replay,
                           const std::filesystem::path& journal, int lease, const MorphoRange* range) {
    if (replay || range) throw std::logic_error("История и replay проверяются рабочим бинарником");
    state_ = std::make_unique<State>(recording, journal, lease);
}

MorphoStream::~MorphoStream() = default;

std::vector<std::string> MorphoStream::request(const std::vector<std::string>& words, bool stoppable) {
    return state_->request(words, stoppable);
}

void MorphoStream::finish() {
    if (!state_) return;
    if (stop_requested()) state_->stop();
    else state_->finish();
    state_.reset();
}
}  // namespace defi_risk
