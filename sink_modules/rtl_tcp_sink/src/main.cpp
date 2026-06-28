#include <utils/networking.h>
#include <imgui.h>
#include <config.h>
#include <core.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/tuner.h>
#include <module.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>
#include <dsp/sink/handler_sink.h>
#include <dsp/buffer/packer.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <mutex>
#include <stdexcept>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name: */ "rtl_tcp_sink",
    /* Description: */ "RTL-TCP IQ stream server for SDR++",
    /* Author: */ "Swen Weiland <swen.weiland@googlemail.com>",
    /* Version: */ 0, 1, 0,
    /* Max instances */ 1
};

ConfigManager config;

// RTL-SDR tuner type reported to rtl_tcp clients (R820T is the most common).
static constexpr uint32_t REPORTED_TUNER_TYPE = 5;
static constexpr uint32_t REPORTED_GAIN_COUNT = 29;

static constexpr size_t IQ_BLOCK_SAMPLES = 65536;
static constexpr double DEFAULT_EXPORT_SAMPLE_RATE = 250000.0;

class RtlTcpSinkModule : public ModuleManager::Instance {
public:
    RtlTcpSinkModule(std::string name) {
        this->name = name;
        exportVfoName = name + "_export";

        writeBuffer = new uint8_t[IQ_BLOCK_SAMPLES * 2];

        config.acquire();
        bool created = false;
        json& inst = config.conf[name];
        if (!config.conf.contains(name)) {
            inst = json::object();
            created = true;
        }
        if (!inst.contains("host")) {
            inst["host"] = "0.0.0.0";
            created = true;
        }
        if (!inst.contains("port")) {
            inst["port"] = 1234;
            created = true;
        }
        if (!inst.contains("listening")) {
            inst["listening"] = false;
            created = true;
        }
        if (!inst.contains("sampleRate")) {
            inst["sampleRate"] = DEFAULT_EXPORT_SAMPLE_RATE;
            created = true;
        }

        std::string host = inst["host"];
        strncpy(hostname, host.c_str(), sizeof(hostname) - 1);
        hostname[sizeof(hostname) - 1] = '\0';
        port = inst["port"];
        exportSampleRate = inst["sampleRate"];
        autoListen = inst["listening"];
        config.release(created);

        if (exportSampleRate <= 0.0) {
            exportSampleRate = DEFAULT_EXPORT_SAMPLE_RATE;
        }

        gui::menu.registerEntry(name, menuHandler, this, this);
    }

    ~RtlTcpSinkModule() {
        stopServer();
        gui::menu.removeEntry(name);
        delete[] writeBuffer;
    }

    void postInit() {
        if (autoListen && enabled) {
            startServer();
        }
    }

    void enable() {
        enabled = true;
    }

    void disable() {
        stopServer();
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    static void menuHandler(void* ctx) {
        RtlTcpSinkModule* _this = (RtlTcpSinkModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;

        bool listening = _this->listener && _this->listener->isListening();

        if (listening) {
            style::beginDisabled();
        }
        if (ImGui::InputText(CONCAT("##_rtl_tcp_sink_host_", _this->name), _this->hostname, sizeof(_this->hostname) - 1)) {
            config.acquire();
            config.conf[_this->name]["host"] = std::string(_this->hostname);
            config.release(true);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt(CONCAT("##_rtl_tcp_sink_port_", _this->name), &_this->port, 0, 0)) {
            config.acquire();
            config.conf[_this->name]["port"] = _this->port;
            config.release(true);
        }
        if (listening) {
            style::endDisabled();
        }

        if (listening && ImGui::Button(CONCAT("Stop##_rtl_tcp_sink_stop_", _this->name), ImVec2(menuWidth, 0))) {
            _this->stopServer();
            config.acquire();
            config.conf[_this->name]["listening"] = false;
            config.release(true);
        }
        else if (!listening && ImGui::Button(CONCAT("Start##_rtl_tcp_sink_start_", _this->name), ImVec2(menuWidth, 0))) {
            _this->startServer();
            config.acquire();
            config.conf[_this->name]["listening"] = true;
            config.release(true);
        }

        ImGui::TextUnformatted("Status:");
        ImGui::SameLine();
        if (_this->clientConnected.load()) {
            ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "Client connected");
        }
        else if (listening) {
            ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "Listening");
        }
        else {
            ImGui::TextUnformatted("Idle");
        }

        if (listening || _this->clientConnected.load()) {
            ImGui::Text("Capture rate: %.0f Hz", sigpath::iqFrontEnd.getSampleRate());
            ImGui::Text("Capture center: %.0f Hz", gui::waterfall.getCenterFrequency());
            ImGui::Text("Export rate: %.0f Hz", _this->exportSampleRate);
            ImGui::Text("Export center: %.0f Hz", _this->exportFrequency);
        }
    }

    bool isFrequencyInRange(double freq) const {
        double center = gui::waterfall.getCenterFrequency();
        double captureBw = sigpath::iqFrontEnd.getSampleRate();
        if (captureBw <= 0.0 || exportSampleRate <= 0.0) {
            return false;
        }
        double halfExport = exportSampleRate / 2.0;
        double captureLow = center - (captureBw / 2.0);
        double captureHigh = center + (captureBw / 2.0);
        return (freq - halfExport) >= captureLow && (freq + halfExport) <= captureHigh;
    }

    void updateExportOffset(double offset) {
        if (exportVfo) {
            exportVfo->setOffset(offset);
        }
    }

    void setExportFrequency(double freq) {
        exportFrequency = freq;

        if (!isFrequencyInRange(freq)) {
            tuner::iqTuning(freq);
            updateExportOffset(0.0);
            flog::info("RTL-TCP sink: tuned receiver to {} Hz", freq);
            return;
        }

        double center = gui::waterfall.getCenterFrequency();
        updateExportOffset(freq - center);
        flog::info("RTL-TCP sink: export center {:.0f} Hz (offset {:.0f} Hz from capture center)", freq, freq - center);
    }

    void setExportSampleRate(double sampleRate) {
        if (sampleRate <= 0.0) {
            return;
        }

        double captureBw = sigpath::iqFrontEnd.getSampleRate();
        if (captureBw > 0.0 && sampleRate > captureBw) {
            sampleRate = captureBw;
            flog::warn("RTL-TCP sink: clamped export sample rate to capture bandwidth ({:.0f} Hz)", sampleRate);
        }

        exportSampleRate = sampleRate;

        config.acquire();
        config.conf[name]["sampleRate"] = exportSampleRate;
        config.release(true);

        if (exportVfo) {
            exportVfo->setOutSamplerate(exportSampleRate, exportSampleRate);
        }

        // A wider export band may no longer fit inside the current capture.
        setExportFrequency(exportFrequency);
        flog::info("RTL-TCP sink: export sample rate set to {:.0f} Hz", exportSampleRate);
    }

    void createExportVfo() {
        if (exportVfo) {
            return;
        }

        if (exportSampleRate <= 0.0) {
            exportSampleRate = DEFAULT_EXPORT_SAMPLE_RATE;
        }

        exportVfo = sigpath::iqFrontEnd.addVFO(exportVfoName, exportSampleRate, exportSampleRate, 0.0);
        if (!exportVfo) {
            throw std::runtime_error("could not create export VFO");
        }

        setExportSampleRate(exportSampleRate);
    }

    void destroyExportVfo() {
        if (!exportVfo) {
            return;
        }

        sigpath::iqFrontEnd.removeVFO(exportVfoName);
        exportVfo = nullptr;
    }

    void startServer() {
        if (listener && listener->isListening()) {
            return;
        }

        try {
            listener = net::listen(hostname, port);
            listener->acceptAsync(clientHandler, this);
            flog::info("RTL-TCP sink listening on {}:{}", hostname, port);
        }
        catch (const std::runtime_error& re) {
            flog::error("RTL-TCP sink: could not start listener: {} ({})", re.what(), std::strerror(errno));
        }
        catch (const std::exception& e) {
            flog::error("RTL-TCP sink: could not start listener: {}", e.what());
        }
    }

    void stopServer() {
        stopStreaming();

        try {
            std::lock_guard<std::mutex> lck(clientMtx);
            if (client) {
                client->close();
                client = nullptr;
            }
            if (listener) {
                listener->close();
                listener = nullptr;
            }
        }
        catch (const std::exception& e) {
            flog::error("RTL-TCP sink: could not stop server: {}", e.what());
        }
    }

    void startStreaming() {
        if (streaming) {
            return;
        }

        exportFrequency = gui::waterfall.getCenterFrequency();

        try {
            createExportVfo();
        }
        catch (const std::exception& e) {
            flog::error("RTL-TCP sink: could not start streaming: {}", e.what());
            return;
        }

        packer.init(&exportVfo->out, IQ_BLOCK_SAMPLES);
        iqSink.init(&packer.out, iqHandler, this);
        packer.start();
        iqSink.start();
        streaming = true;
    }

    void stopStreaming() {
        if (!streaming) {
            return;
        }

        iqSink.stop();
        packer.stop();
        destroyExportVfo();
        streaming = false;
    }

    static void clientHandler(net::Conn _client, void* ctx) {
        RtlTcpSinkModule* _this = (RtlTcpSinkModule*)ctx;
        flog::info("RTL-TCP sink: client connected");

        {
            std::lock_guard<std::mutex> lck(_this->clientMtx);
            _this->client = std::move(_client);
        }

        if (!_this->client || !_this->client->isOpen()) {
            _this->scheduleNextAccept();
            return;
        }

        uint8_t dongleInfo[12];
        std::memcpy(dongleInfo, "RTL0", 4);
        uint32_t tunerType = htonl(REPORTED_TUNER_TYPE);
        uint32_t gainCount = htonl(REPORTED_GAIN_COUNT);
        std::memcpy(dongleInfo + 4, &tunerType, sizeof(tunerType));
        std::memcpy(dongleInfo + 8, &gainCount, sizeof(gainCount));
        _this->client->write(sizeof(dongleInfo), dongleInfo);

        _this->clientConnected.store(true);
        _this->startStreaming();
        _this->client->readAsync(5, _this->cmdBuf, dataHandler, _this, false);
        _this->client->waitForEnd();

        _this->clientConnected.store(false);
        _this->stopStreaming();

        {
            std::lock_guard<std::mutex> lck(_this->clientMtx);
            if (_this->client) {
                _this->client->close();
                _this->client = nullptr;
            }
        }

        flog::info("RTL-TCP sink: client disconnected");
        _this->scheduleNextAccept();
    }

    void scheduleNextAccept() {
        if (listener && listener->isListening()) {
            listener->acceptAsync(clientHandler, this);
        }
    }

    static void dataHandler(int count, uint8_t* data, void* ctx) {
        RtlTcpSinkModule* _this = (RtlTcpSinkModule*)ctx;
        if (count < 5) {
            return;
        }

        uint32_t arg = ntohl(*reinterpret_cast<uint32_t*>(data + 1));
        _this->commandHandler(data[0], arg);

        std::lock_guard<std::mutex> lck(_this->clientMtx);
        if (_this->client && _this->client->isOpen()) {
            _this->client->readAsync(5, _this->cmdBuf, dataHandler, _this, false);
        }
    }

    void commandHandler(uint8_t cmd, uint32_t arg) {
        switch (cmd) {
        case 0x01: // SET_FREQUENCY
            setExportFrequency((double)arg);
            break;
        case 0x02: // SET_SAMPLE_RATE
            setExportSampleRate((double)arg);
            break;
        case 0x03: // SET_GAIN_MODE
        case 0x04: // SET_GAIN
        case 0x05: // SET_FREQ_CORRECTION
        case 0x06: // SET_IF_GAIN
        case 0x07: // SET_TEST_MODE
        case 0x08: // SET_AGC_MODE
        case 0x09: // SET_DIRECT_SAMPLING
        case 0x0a: // SET_OFFSET_TUNING
        case 0x0b: // SET_RTL_XTAL
        case 0x0c: // SET_TUNER_XTAL
        case 0x0d: // SET_GAIN_BY_INDEX
        case 0x0e: // SET_BIAS_TEE
            // Hardware-specific commands are ignored when streaming from SDR++.
            break;
        default:
            break;
        }
    }

    static void iqHandler(dsp::complex_t* data, int count, void* ctx) {
        RtlTcpSinkModule* _this = (RtlTcpSinkModule*)ctx;

        std::lock_guard<std::mutex> lck(_this->clientMtx);
        if (!_this->client || !_this->client->isOpen() || !_this->clientConnected.load()) {
            return;
        }

        if (count > (int)IQ_BLOCK_SAMPLES) {
            count = (int)IQ_BLOCK_SAMPLES;
        }

        for (int i = 0; i < count; i++) {
            float re = std::clamp((data[i].re * 127.0f) + 128.0f, 0.0f, 255.0f);
            float im = std::clamp((data[i].im * 127.0f) + 128.0f, 0.0f, 255.0f);
            _this->writeBuffer[(2 * i)] = (uint8_t)re;
            _this->writeBuffer[(2 * i) + 1] = (uint8_t)im;
        }

        _this->client->write(2 * count, _this->writeBuffer);
    }

    std::string name;
    std::string exportVfoName;
    bool enabled = true;
    bool autoListen = false;

    char hostname[1024] = "0.0.0.0";
    int port = 1234;

    uint8_t cmdBuf[5];
    uint8_t* writeBuffer = nullptr;

    net::Listener listener;
    net::Conn client;
    std::mutex clientMtx;
    std::atomic<bool> clientConnected{false};

    dsp::channel::RxVFO* exportVfo = nullptr;
    double exportSampleRate = DEFAULT_EXPORT_SAMPLE_RATE;
    double exportFrequency = 0.0;

    dsp::buffer::Packer<dsp::complex_t> packer;
    dsp::sink::Handler<dsp::complex_t> iqSink;
    bool streaming = false;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    config.setPath(core::args["root"].s() + "/rtl_tcp_sink_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT void* _CREATE_INSTANCE_(std::string name) {
    return new RtlTcpSinkModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (RtlTcpSinkModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
