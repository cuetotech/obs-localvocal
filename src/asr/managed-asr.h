#pragma once
#include <atomic>
#include <functional>
#include <string>
#include <QProcess>

struct obs_data;
class QWidget;

namespace localvocal::asr {
struct ManagedOptions {
    bool enabled = false;
    std::string backend, model, device, device_id;
    int gpu = 0, right_context = 1, endpoint = 800;
    bool operator==(const ManagedOptions &other) const {
        return enabled == other.enabled && backend == other.backend && model == other.model &&
            device == other.device && device_id == other.device_id && gpu == other.gpu &&
            right_context == other.right_context && endpoint == other.endpoint;
    }
};
ManagedOptions read_managed_options(obs_data *settings, const std::string &backend);
bool valid_managed_options(const ManagedOptions &options);

// Owned by the ASR worker, never the OBS audio callback or UI. The child
// supervisor's Windows Job Object contains the actual service process.
class ManagedProcess {
public:
    ManagedProcess() = default;
    ~ManagedProcess();
    ManagedProcess(const ManagedProcess &) = delete;
    ManagedProcess &operator=(const ManagedProcess &) = delete;
    bool start(const ManagedOptions &options, const std::function<bool()> &cancelled);
    bool alive();
    void stop();
    int port() const { return port_; }
    const std::string &model() const { return model_; }
    const std::string &token() const { return token_; }
private:
    QProcess process_;
    int port_ = 0;
    std::string model_, token_;
};
void open_managed_asr_manager(QWidget *parent);
} // namespace localvocal::asr
