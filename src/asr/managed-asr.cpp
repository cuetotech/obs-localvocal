#include "managed-asr.h"
#include "transcribe-contract.h"
#include "plugin-support.h"
#include <obs-module.h>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QVBoxLayout>

namespace localvocal::asr {
namespace {
QString resource(const char *file, bool config = false)
{
    char *path = config ? obs_module_config_path(file) : obs_module_file(file);
    if (!path) return {};
    const auto result = QDir::toNativeSeparators(QFileInfo(QString::fromUtf8(path)).absoluteFilePath());
    bfree(path);
    return result;
}

bool command(QProcess &process, const QString &action, const ManagedOptions &o, QStringList &arguments)
{
    const auto python = resource("asr-manager/python/python.exe");
    const auto manager = resource("asr-manager/manager.py");
    const auto root = resource("asr-managed", true);
    if (python.isEmpty() || manager.isEmpty() || root.isEmpty() ||
        !QFileInfo(python).isFile() || !QFileInfo(manager).isFile() || !valid_managed_options(o))
        return false;
    process.setProgram(python);
    process.setWorkingDirectory(QFileInfo(python).absolutePath());
    auto env = QProcessEnvironment::systemEnvironment();
    for (const auto *key : {"PYTHONPATH", "PYTHONHOME", "TRANSCRIBE_LIBRARY", "NEMO_SPEECH_HTTP_API_KEY"})
        env.remove(QString::fromLatin1(key));
    const auto system = env.value("SystemRoot", "C:/Windows");
    env.insert("PATH", QDir::toNativeSeparators(system + "/System32") + ";" + QDir::toNativeSeparators(system));
    process.setProcessEnvironment(env);
    process.setStandardErrorFile(QProcess::nullDevice());
    arguments = {"-B", manager, action, "--root", root,
                 "--backend", QString::fromStdString(o.backend),
                 "--model", QString::fromStdString(o.model),
                 "--device", QString::fromStdString(o.device),
                 "--device-id", QString::fromStdString(o.device_id),
                 "--gpu", QString::number(o.gpu),
                 "--right-context", QString::number(o.right_context),
                 "--endpoint", QString::number(o.endpoint)};
    return true;
}

ManagedOptions dialog_options(QComboBox *model, QComboBox *device)
{
    ManagedOptions o;
    o.enabled = true;
    o.model = model->currentData().toString().toStdString();
    o.backend = o.model == "nemotron" ? "nemo" : "transcribe_cpp";
    o.device = device->currentData().toString().toStdString();
    return o;
}

void kill_process(QProcess &process)
{
    if (process.state() == QProcess::NotRunning) return;
    process.kill();
    process.waitForFinished(2000);
}
}

ManagedOptions read_managed_options(obs_data *s, const std::string &backend)
{
    ManagedOptions o;
    o.enabled = obs_data_get_bool(s, "asr_managed");
    o.backend = backend;
    o.model = backend == "nemo" ? "nemotron" : obs_data_get_string(s, "transcribe_managed_model");
    o.device = obs_data_get_string(s, "asr_managed_device");
    o.device_id = obs_data_get_string(s, "transcribe_managed_device_id");
    o.gpu = static_cast<int>(obs_data_get_int(s, "nemo_managed_gpu"));
    o.right_context = static_cast<int>(obs_data_get_int(s, "nemo_right_context"));
    o.endpoint = static_cast<int>(obs_data_get_int(s, "nemo_endpoint_ms"));
    return o;
}

bool valid_managed_options(const ManagedOptions &o)
{
    return o.enabled && (o.device == "cuda" || o.device == "cpu" || o.device == "vulkan") &&
        ((o.backend == "nemo" && o.model == "nemotron") ||
         (o.backend == "transcribe_cpp" && (o.model == "sensevoice" || o.model == "qwen"))) &&
        o.device_id.size() <= 256 && o.gpu >= 0 && o.gpu <= 15 &&
        (o.right_context == 0 || o.right_context == 1 || o.right_context == 3 ||
         o.right_context == 6 || o.right_context == 13) && o.endpoint >= 200 && o.endpoint <= 2000;
}

ManagedProcess::~ManagedProcess() { stop(); }

bool ManagedProcess::start(const ManagedOptions &o, const std::function<bool()> &cancelled)
{
    QStringList args;
    if (!command(process_, "serve", o, args)) {
        obs_log(LOG_ERROR, "Managed ASR: installer/supervisor unavailable or invalid settings");
        return false;
    }
    process_.setArguments(args);
    process_.start();
    if (!process_.waitForStarted(2000)) {
        obs_log(LOG_ERROR, "Managed ASR: supervisor could not start");
        return false;
    }
    QElapsedTimer timer;
    timer.start();
    QByteArray pending;
    while (!cancelled() && timer.elapsed() < 180000) {
        process_.waitForReadyRead(100);
        pending += process_.readAllStandardOutput();
        if (pending.size() > 16384) break;
        while (pending.contains('\n')) {
            const auto end = pending.indexOf('\n');
            auto line = pending.left(end).trimmed();
            pending.remove(0, end + 1);
            if (line.startsWith("ERROR ")) {
                // The helper emits only its predefined, bounded error messages.
                obs_log(LOG_ERROR, "Managed ASR: %s", line.mid(6).left(250).constData());
                stop();
                return false;
            }
            if (!line.startsWith("READY ")) continue;
            const auto data = QJsonDocument::fromJson(line.mid(6));
            const auto obj = data.object();
            port_ = obj.value("port").toInt();
            model_ = obj.value("model").toString().toStdString();
            token_ = obj.value("token").toString().toStdString();
            const auto expected = o.backend == "nemo" ? "somang-nemotron-3.5-q8" : o.model;
            if (port_ < 1024 || port_ > 65535 || model_ != expected ||
                (o.backend == "transcribe_cpp" && !valid_transcribe_secret(token_)) ||
                (o.backend == "nemo" && !token_.empty()) || !alive() || cancelled()) {
                stop();
                return false;
            }
            obs_log(LOG_INFO, "Managed ASR ready: backend=%s model=%s device=%s",
                    o.backend.c_str(), o.model.c_str(), o.device.c_str());
            return true;
        }
        if (!alive()) break;
    }
    if (!cancelled()) obs_log(LOG_ERROR, "Managed ASR: readiness failed or timed out; no fallback");
    stop();
    return false;
}

bool ManagedProcess::alive()
{
    if (process_.state() == QProcess::NotRunning) return false;
    process_.waitForFinished(0);
    // No speech is sent to the helper stdout. Discard bounded control diagnostics.
    process_.readAllStandardError();
    return process_.state() != QProcess::NotRunning;
}

void ManagedProcess::stop()
{
    if (process_.state() != QProcess::NotRunning) {
        process_.write("STOP\n");
        process_.closeWriteChannel();
        if (!process_.waitForFinished(2000)) kill_process(process_);
    }
    port_ = 0;
    model_.clear();
    token_.clear();
}

void open_managed_asr_manager(QWidget *parent)
{
    QDialog dialog(parent);
    dialog.setWindowTitle("LocalVocal - Manage ASR engines");
    dialog.resize(540, 260);
    auto *layout = new QVBoxLayout(&dialog);
    auto *intro = new QLabel("Install a local speech engine and model. Choose the same model and device in the filter. "
                             "No downloads occur automatically.", &dialog);
    intro->setWordWrap(true);
    layout->addWidget(intro);
    auto *model = new QComboBox(&dialog);
    model->addItem("NeMo - Nemotron 3.5 Q8 (OpenMDW-1.1)", "nemotron");
    model->addItem("transcribe.cpp - SenseVoice Small Q8 (FunASR model-license)", "sensevoice");
    model->addItem("transcribe.cpp - Qwen3-ASR 0.6B Q8 (Apache-2.0)", "qwen");
    layout->addWidget(model);
    auto *device = new QComboBox(&dialog);
    device->addItem("NVIDIA CUDA", "cuda");
    device->addItem("Vulkan", "vulkan");
    device->addItem("CPU", "cpu");
    layout->addWidget(device);
    auto *status = new QLabel("Choose a package, then Verify or Install.", &dialog);
    status->setWordWrap(true);
    layout->addWidget(status);
    auto *buttons = new QHBoxLayout;
    auto *install = new QPushButton("Install", &dialog);
    auto *verify = new QPushButton("Verify", &dialog);
    auto *remove = new QPushButton("Remove", &dialog);
    auto *cancel = new QPushButton("Cancel operation", &dialog);
    auto *close = new QPushButton("Close", &dialog);
    cancel->setEnabled(false);
    for (auto *b : {install, verify, remove, cancel, close}) buttons->addWidget(b);
    layout->addLayout(buttons);
    QProcess process;
    QByteArray pending;
    const auto busy = [&](bool active) {
        for (auto *b : {install, verify, remove}) b->setEnabled(!active);
        model->setEnabled(!active);
        device->setEnabled(!active);
        cancel->setEnabled(active);
    };
    const auto run = [&](const QString &action) {
        if (process.state() != QProcess::NotRunning) return;
        const auto o = dialog_options(model, device);
        if (action == "install" &&
            QMessageBox::question(&dialog, "Download model and runtime",
                "Download the selected upstream runtime and model (up to about 1.4 GB). "
                "By continuing, confirm you reviewed the applicable model/runtime license. "
                "No administrator access is required.") != QMessageBox::Yes) return;
        if (action == "remove" &&
            QMessageBox::question(&dialog, "Remove selected package",
                "Remove only the selected installed model/device package? Active packages are protected.") != QMessageBox::Yes) return;
        QStringList args;
        if (!command(process, action, o, args)) {
            status->setText("Manager package missing or invalid selection.");
            return;
        }
        pending.clear();
        busy(true);
        status->setText("Working...");
        process.setArguments(args);
        process.start();
    };
    QObject::connect(&process, &QProcess::readyReadStandardOutput, &dialog, [&] {
        pending += process.readAllStandardOutput();
        if (pending.size() > 16384) {
            status->setText("Unexpected supervisor output.");
            process.kill();
            pending.clear();
            return;
        }
        while (pending.contains('\n')) {
            const auto end = pending.indexOf('\n');
            const auto line = pending.left(end).trimmed();
            pending.remove(0, end + 1);
            if (!line.isEmpty() && !line.startsWith("READY "))
                status->setText(QString::fromUtf8(line.left(400)));
        }
    });
    QObject::connect(&process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), &dialog,
        [&](int code, QProcess::ExitStatus how) {
            if (how != QProcess::NormalExit) status->setText("Operation cancelled or interrupted. Incomplete downloads are not installed.");
            else if (code != 0 && !status->text().startsWith("ERROR"))
                status->setText("Operation failed. Check the package, network and available disk space.");
            busy(false);
        });
    QObject::connect(&process, &QProcess::errorOccurred, &dialog, [&](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            status->setText("Managed installer could not start.");
            busy(false);
        }
    });
    QObject::connect(install, &QPushButton::clicked, &dialog, [&] { run("install"); });
    QObject::connect(verify, &QPushButton::clicked, &dialog, [&] { run("verify"); });
    QObject::connect(remove, &QPushButton::clicked, &dialog, [&] { run("remove"); });
    QObject::connect(cancel, &QPushButton::clicked, &dialog, [&] { process.kill(); });
    QObject::connect(close, &QPushButton::clicked, &dialog, &QDialog::accept);
    dialog.exec();
    // QProcess is stack-owned; no asynchronous callbacks outlive this modal dialog.
    kill_process(process);
}
} // namespace localvocal::asr
