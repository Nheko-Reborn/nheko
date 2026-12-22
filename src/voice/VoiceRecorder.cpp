// SPDX-FileCopyrightText: Nheko Contributors
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "VoiceRecorder.h"

#include <QAudio>
#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioInput>
#include <QAudioSource>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QMediaCaptureSession>
#include <QMediaDevices>
#include <QMediaFormat>
#include <QMediaRecorder>
#include <QStandardPaths>
#include <QDataStream>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "Logging.h"

VoiceRecorder *VoiceRecorder::instance_ = nullptr;

VoiceRecorder *
VoiceRecorder::create(QQmlEngine *qmlEngine, QJSEngine *)
{
    // Normally the recorder is constructed during startup (main.cpp). This
    // safety net keeps the QML singleton from resolving to null (which would
    // silently break every recording binding and click handler in the
    // composer) if it is ever touched earlier than that.
    if (!instance_) {
        instance_ = new VoiceRecorder();
        nhlog::ui()->warn("VoiceRecorder: constructed on demand by the QML engine");
    }

    Q_ASSERT(qmlEngine->thread() == instance_->thread());

    QJSEngine::setObjectOwnership(instance_, QJSEngine::CppOwnership);
    return instance_;
}

VoiceRecorder *
VoiceRecorder::instance()
{
    if (!instance_)
        instance_ = new VoiceRecorder();
    return instance_;
}

// The destructor has to live here, because the multimedia classes are only
// forward declared in the header, so the implicitly generated destructor
// would fail to instantiate the std::unique_ptr members.
VoiceRecorder::~VoiceRecorder() = default;

VoiceRecorder::VoiceRecorder(QObject *parent)
  : QObject(parent)
{
    elapsedTicker_.setInterval(100);
    connect(&elapsedTicker_, &QTimer::timeout, this, [this]() {
        if (!recording_)
            return;

        elapsedMs_ = recordClock_.elapsed();
        emit elapsedMsChanged();

        // watch the Qt recorder for the first byte of audio data, so the
        // start watchdog can detect a silently failing backend
        if (engine_ == Engine::QtOpus && !qtGotData_ && recorder_) {
            if (recorder_->duration() > 0) {
                qtGotData_ = true;
                nhlog::ui()->info("VoiceRecorder: Qt recorder is producing audio");
            }
        }
        // same for the raw WAV engine
        if (engine_ == Engine::QtWav && !qtGotData_ && wavDevice_ && wavDevice_->size() > 44) {
            qtGotData_ = true;
            nhlog::ui()->info("VoiceRecorder: QAudioSource is producing audio");
        }
    });

    levelTicker_.setInterval(100);
    connect(&levelTicker_, &QTimer::timeout, this, [this]() {
        if (!recording_ || engine_ == Engine::QtWav)
            return;

        // compute the RMS of everything that arrived since the last tick
        const auto samples = levelBuffer_;
        levelBuffer_.clear();

        if (!samples.isEmpty()) {
            const auto count = samples.size() / static_cast<int>(sizeof(int16_t));
            if (count > 0) {
                double sumSquares = 0.0;
                for (int i = 0; i < count; i++) {
                    int16_t sample;
                    std::memcpy(&sample, samples.constData() + i * sizeof(int16_t), sizeof(int16_t));
                    const auto s = static_cast<double>(sample) / 32768.0;
                    sumSquares += s * s;
                }
                double rms = std::sqrt(sumSquares / static_cast<double>(count));
                // boost typical mic levels so the bars are actually visible
                rms = std::clamp(rms * 4.0, 0.0, 1.0);
                levels_.push_back(rms);
                while (levels_.size() > MAX_RECORDING_MS / 100)
                    levels_.pop_front();
                emit liveLevelsChanged();
            }
        }
    });

    // hard cap on the recording length
    maxLengthTimer_.setSingleShot(true);
    maxLengthTimer_.setInterval(MAX_RECORDING_MS);
    connect(&maxLengthTimer_, &QTimer::timeout, this, &VoiceRecorder::stopRecording);

    // if an engine produced no audio within START_TIMEOUT_MS, move on to
    // the next one instead of leaving the user with a stuck UI
    startWatchdog_.setSingleShot(true);
    startWatchdog_.setInterval(START_TIMEOUT_MS);
    connect(&startWatchdog_, &QTimer::timeout, this, [this]() {
        if (!recording_ || stopPending_ || switchingEngine_)
            return;

        bool hasData = false;
        switch (engine_) {
        case Engine::GStreamer:
            hasData =
#ifdef VOICE_GSTREAMER
              gstGotData_;
#else
              false;
#endif
            break;
        case Engine::QtOpus:
            hasData = qtGotData_;
            break;
        case Engine::QtWav:
            hasData = qtGotData_;
            break;
        case Engine::None:
            return;
        }

        if (!hasData) {
#ifdef VOICE_GSTREAMER
            // log the pipeline state, so a watchdog failure can be told
            // apart from a dead bus in the logs
            if (engine_ == Engine::GStreamer && gstPipeline_) {
                GstState cur = GST_STATE_NULL, pend = GST_STATE_VOID_PENDING;
                gst_element_get_state(gstPipeline_, &cur, &pend, 0);
                nhlog::ui()->warn("VoiceRecorder: GStreamer watchdog: pipeline {} (pending {}), "
                                  "playing reached: {}, bus messages seen: {}",
                                  gst_element_state_get_name(cur),
                                  gst_element_state_get_name(pend),
                                  gstWasPlaying_,
                                  gstBusMessagesSeen_);
            }
#endif
            recordingFailed(QStringLiteral("no audio data after %1 ms").arg(START_TIMEOUT_MS));
        }
    });

    // if stopping an engine takes longer than STOP_TIMEOUT_MS, force the
    // recording to finish so the UI never gets stuck
    stopWatchdog_.setSingleShot(true);
    stopWatchdog_.setInterval(STOP_TIMEOUT_MS);
    connect(&stopWatchdog_, &QTimer::timeout, this, [this]() {
        if (stopPending_)
            finishRecording();
    });

#ifdef VOICE_GSTREAMER
    // GStreamer delivers bus messages (level data, errors, EOS) through the
    // GLib main loop, which the Qt event loop of this build does not run.
    // Poll the bus from a timer instead, so the messages always arrive.
    gstBusTicker_.setInterval(50);
    connect(&gstBusTicker_, &QTimer::timeout, this, &VoiceRecorder::pollGstBus);

    // same polling pattern for the background WAV -> Ogg/Opus encoding
    txBusTicker_.setInterval(50);
    connect(&txBusTicker_, &QTimer::timeout, this, &VoiceRecorder::pollTxBus);
    txWatchdog_.setSingleShot(true);
    connect(&txWatchdog_, &QTimer::timeout, this, [this]() {
        nhlog::ui()->warn("VoiceRecorder: Ogg/Opus encoding timed out, keeping the WAV");
        finishWavTranscode(false);
    });
#endif
}

QVariantList
VoiceRecorder::liveLevels() const
{
    QVariantList list;
    const auto count = std::min<std::size_t>(levels_.size(), LIVE_BARS);
    list.reserve(static_cast<int>(count));
    for (auto it = levels_.end() - count; it != levels_.end(); ++it)
        list.push_back(*it);
    return list;
}

QString
VoiceRecorder::newRecordingPath(const QString &suffix) const
{
    const auto base = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    return base + QStringLiteral("/nheko-voice-%1.%2")
                    .arg(QDateTime::currentMSecsSinceEpoch())
                    .arg(suffix);
}

void
VoiceRecorder::setError(const QString &message)
{
    if (error_ == message)
        return;
    error_ = message;
    if (!message.isEmpty())
        nhlog::ui()->error("VoiceRecorder: {}", message.toStdString());
    emit errorChanged();
}

void
VoiceRecorder::clearError()
{
    setError(QString());
}

void
VoiceRecorder::markEngineSilence(Engine e, bool silent)
{
    const auto it = std::find(silentEngines_.begin(), silentEngines_.end(), e);
    if (silent && it == silentEngines_.end())
        silentEngines_.push_back(e);
    else if (!silent && it != silentEngines_.end())
        silentEngines_.erase(it);
}

void
VoiceRecorder::startRecording()
{
    if (recording_ || hasRecording_ || switchingEngine_)
        return;

    setError(QString());

    // log every capture source the system offers, so a recording that
    // comes out silent can be traced back to the wrong default input
    const auto inputs = QMediaDevices::audioInputs();
    for (const auto &in : inputs) {
        nhlog::ui()->info("VoiceRecorder: input \"{}\" (default: {}, id \"{}\")",
                          in.description().toStdString(),
                          in.isDefault() ? "yes" : "no",
                          QString::fromUtf8(in.id()).toStdString());
    }
    if (inputs.isEmpty())
        nhlog::ui()->warn("VoiceRecorder: the system reports no audio inputs at all");

#ifdef VOICE_GSTREAMER
    // nheko only initializes GStreamer when VoIP is enabled, so the voice
    // recorder must not rely on it being done already, otherwise every
    // gst_element_factory_find() silently fails and the engine is skipped
    if (!gst_is_initialized()) {
        GError *err = nullptr;
        if (!gst_init_check(nullptr, nullptr, &err)) {
            nhlog::ui()->error("VoiceRecorder: gst_init_check failed: {}",
                               err ? err->message : "unknown error");
            g_clear_error(&err);
        }
    }
    if (!gstChecked_) {
        gstChecked_ = true;
        gstAvailable_ = gst_element_factory_find("autoaudiosrc") != nullptr &&
                        gst_element_factory_find("opusenc") != nullptr &&
                        gst_element_factory_find("oggmux") != nullptr &&
                        gst_element_factory_find("filesink") != nullptr;
        nhlog::ui()->info("VoiceRecorder: GStreamer fallback {}",
                          gstAvailable_ ? "available" : "not available");
    }
#endif

    engines_.clear();
    engineTry_ = 0;

    // The standard QMediaRecorder path goes first: it encodes Ogg/Opus with
    // the platform encoder and its recordings have been verified end-to-end
    // (local preview, remote playback) on real devices. The raw QAudioSource
    // capture stays as a fallback for backends where QMediaRecorder has been
    // observed to advance its duration without writing any microphone
    // samples (seen with the FFmpeg backend), a silent failure that is
    // indistinguishable from a quiet speaker; its PCM is encoded to Ogg/Opus
    // with GStreamer after the recording. Qt's own recorder and a GStreamer
    // capture pipeline stay available as fallback engines.
    const bool qtAudioPossible = !QMediaDevices::defaultAudioInput().isNull();
    if (qtAudioPossible) {
        engines_.push_back(Engine::QtOpus);
        engines_.push_back(Engine::QtWav);
    }
#ifdef VOICE_GSTREAMER
    if (gstAvailable_)
        engines_.push_back(Engine::GStreamer);
#endif

    if (engines_.empty()) {
        setError(tr("No microphone found."));
        return;
    }

    // an engine that produced a working recording before is tried first,
    // so a backend that only works after a failed first attempt does not
    // cost the user a failed recording every single time
    if (lastGoodEngine_ != Engine::None) {
        const auto it = std::find(engines_.begin(), engines_.end(), lastGoodEngine_);
        if (it != engines_.end() && it != engines_.begin()) {
            std::rotate(engines_.begin(), it, it + 1);
            nhlog::ui()->info("VoiceRecorder: preferring engine {} (worked before)",
                              engineName(lastGoodEngine_));
        }
    }

    // an engine that already delivered digital silence goes last, so a
    // backend that cannot hear the microphone does not shadow a working
    // one; if every engine is marked, the usual order is kept
    if (!silentEngines_.empty() && silentEngines_.size() < engines_.size()) {
        const auto isMarked = [this](Engine e) {
            return std::find(silentEngines_.begin(), silentEngines_.end(), e) !=
                   silentEngines_.end();
        };
        std::stable_sort(engines_.begin(), engines_.end(),
                         [&isMarked](Engine a, Engine b) { return !isMarked(a) && isMarked(b); });
    }

    QStringList order;
    for (const auto e : engines_)
        order << QLatin1String(engineName(e));
    nhlog::ui()->info("VoiceRecorder: engine order: {}",
                      order.join(QStringLiteral(", ")).toStdString());

    levels_.clear();
    levelBuffer_.clear();
    engineErrors_.clear();
    elapsedMs_   = 0;
    stopPending_ = false;

    recording_ = true; // stays true across engine switches, no UI flicker
    beginRecording();

    if (!recording_) {
        // failed on all engines
        resetToIdle(false);
        return;
    }

    elapsedTicker_.start();
    maxLengthTimer_.start();
    emit recordingChanged();
    emit elapsedMsChanged();
}

void
VoiceRecorder::beginRecording()
{
    if (engineTry_ >= static_cast<int>(engines_.size())) {
        nhlog::ui()->error("VoiceRecorder: all {} recording engines failed", engines_.size());
        if (engineErrors_.isEmpty())
            setError(tr("Could not record audio: no working audio capture backend was found."));
        else
            setError(tr("Could not record audio: %1").arg(engineErrors_.join(QStringLiteral("; "))));
        resetToIdle(false);
        recording_ = false;
        return;
    }

    engine_ = engines_[engineTry_];
    engineFailureReason_.clear();
    outputPath_ = newRecordingPath(engine_ == Engine::QtWav ? QStringLiteral("wav")
                                                            : QStringLiteral("ogg"));

    bool ok = false;
    switch (engine_) {
    case Engine::GStreamer:
        nhlog::ui()->info("VoiceRecorder: starting GStreamer engine");
        ok = startGst();
        break;
    case Engine::QtOpus:
        nhlog::ui()->info("VoiceRecorder: starting Qt Opus engine");
        ok = startQtOpus();
        break;
    case Engine::QtWav:
        nhlog::ui()->info("VoiceRecorder: starting Qt WAV engine");
        ok = startQtWav();
        break;
    case Engine::None:
        return;
    }

    if (!ok) {
        nhlog::ui()->warn("VoiceRecorder: engine {} failed to start", static_cast<int>(engine_));
        if (engineFailureReason_.isEmpty())
            engineFailureReason_ =
              QStringLiteral("%1: failed to start").arg(engineName(engine_));
        if (engineErrors_.isEmpty() || engineErrors_.last() != engineFailureReason_)
            engineErrors_.push_back(engineFailureReason_);
        engineFailureReason_.clear();
        teardownCurrentEngine(true);
        engineTry_++;
        beginRecording();
        return;
    }

    // the tickers were stopped by the previous engine's teardown
    elapsedTicker_.start();
    maxLengthTimer_.start();

    qtGotData_ = false;
#ifdef VOICE_GSTREAMER
    gstGotData_ = false;
#endif
    elapsedMs_ = 0;
    recordClock_.restart();
    startWatchdog_.start();
}

void
VoiceRecorder::recordingFailed(const QString &reason)
{
    if (switchingEngine_)
        return;
    switchingEngine_ = true;

    nhlog::ui()->warn("VoiceRecorder: engine failed ({}), trying the next one",
                      reason.toStdString());
    engineErrors_.push_back(
      QStringLiteral("%1: %2").arg(engineName(engine_), reason));
    teardownCurrentEngine(true);
    stopInternalSources();

    engineTry_++;
    beginRecording();

    switchingEngine_ = false;
}

void
VoiceRecorder::teardownCurrentEngine(bool deletePartialFile)
{
    startWatchdog_.stop();
    stopWatchdog_.stop();

    switch (engine_) {
    case Engine::GStreamer:
        stopGstPipeline();
        break;
    case Engine::QtOpus:
        cleanupOpusSession();
        stopLevelMeter();
        break;
    case Engine::QtWav:
        levelSource_.reset();
        wavDevice_.reset();
        break;
    case Engine::None:
        break;
    }

    if (deletePartialFile && !outputPath_.isEmpty()) {
        QFile::remove(outputPath_);
    }
    outputPath_.clear();
    levelBuffer_.clear();
}

void
VoiceRecorder::startLevelMeter()
{
    QAudioDevice input = QMediaDevices::defaultAudioInput();
    if (input.isNull())
        return;

    QAudioFormat fmt;
    fmt.setSampleRate(8000);
    fmt.setChannelCount(1);
    fmt.setSampleFormat(QAudioFormat::Int16);

    levelSource_ = std::make_unique<QAudioSource>(input, fmt, this);
    levelDevice_ = levelSource_->start();
    if (!levelDevice_) {
        // level metering is optional, recording can continue without it
        nhlog::ui()->warn("VoiceRecorder: level meter could not start, waveform preview disabled");
        levelSource_.reset();
        return;
    }

    connect(levelDevice_, &QIODevice::readyRead, this, [this]() {
        if (recording_)
            levelBuffer_ += levelDevice_->readAll();
    });

    levelTicker_.start();
}

void
VoiceRecorder::stopLevelMeter()
{
    levelTicker_.stop();
    if (levelSource_) {
        levelSource_->stop();
        levelSource_.reset();
        levelDevice_ = nullptr;
    }
}

#ifdef VOICE_GSTREAMER

const char *
VoiceRecorder::engineName(Engine e)
{
    switch (e) {
    case Engine::GStreamer:
        return "GStreamer";
    case Engine::QtOpus:
        return "Qt";
    case Engine::QtWav:
        return "WAV";
    case Engine::None:
        break;
    }
    return "?";
}

bool
VoiceRecorder::startGst()
{
    if (!gst_is_initialized())
        gst_init_check(nullptr, nullptr, nullptr);

    GstElement *pipeline = gst_pipeline_new("nheko-voice-recorder");
    GstElement *src      = gst_element_factory_make("autoaudiosrc", "audiosrc");
    GstElement *conv     = gst_element_factory_make("audioconvert", nullptr);
    GstElement *lvl      = gst_element_factory_make("level", nullptr);
    GstElement *resample = gst_element_factory_make("audioresample", nullptr);
    GstElement *enc      = gst_element_factory_make("opusenc", nullptr);
    GstElement *mux      = gst_element_factory_make("oggmux", nullptr);
    GstElement *sink     = gst_element_factory_make("filesink", nullptr);

    if (!pipeline || !src || !conv || !lvl || !resample || !enc || !mux || !sink) {
        nhlog::ui()->warn("VoiceRecorder: GStreamer elements missing ({}{}{}{}{}{}{}{})",
                          pipeline ? "" : "pipeline ",
                          src ? "" : "autoaudiosrc ",
                          conv ? "" : "audioconvert ",
                          lvl ? "" : "level ",
                          resample ? "" : "audioresample ",
                          enc ? "" : "opusenc ",
                          mux ? "" : "oggmux ",
                          sink ? "" : "filesink");
        engineFailureReason_ = QStringLiteral("GStreamer: missing recording elements");
        for (GstElement *e : {src, conv, lvl, resample, enc, mux, sink}) {
            if (e)
                gst_object_unref(e);
        }
        if (pipeline)
            gst_object_unref(pipeline);
        return false;
    }

    g_object_set(sink, "location", outputPath_.toStdString().c_str(), nullptr);
    // live level data for the waveform preview, every 100 ms
    g_object_set(lvl, "interval", static_cast<guint64>(100 * GST_MSECOND), nullptr);

    gst_bin_add_many(
      GST_BIN(pipeline), src, conv, lvl, resample, enc, mux, sink, nullptr);
    if (!gst_element_link_many(src, conv, lvl, resample, enc, mux, sink, nullptr)) {
        nhlog::ui()->warn("VoiceRecorder: could not link the GStreamer recording pipeline");
        engineFailureReason_ = QStringLiteral("GStreamer: could not link the pipeline");
        gst_object_unref(pipeline);
        return false;
    }

    GstBus *bus = gst_element_get_bus(pipeline);
    if (!bus) {
        nhlog::ui()->warn("VoiceRecorder: GStreamer pipeline has no bus");
        engineFailureReason_ = QStringLiteral("GStreamer: pipeline has no bus");
        gst_object_unref(pipeline);
        return false;
    }

    gstPipeline_ = pipeline;
    gstBus_      = bus;

    gstBusMessagesSeen_ = 0;
    gstWasPlaying_      = false;

    const auto ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        nhlog::ui()->warn("VoiceRecorder: GStreamer pipeline refused to start");
        engineFailureReason_ = QStringLiteral("GStreamer: pipeline refused to start");
        stopGstPipeline();
        return false;
    }

    // the bus is polled from the Qt event loop (see pollGstBus), because the
    // GLib main context that gst_bus_add_watch relies on is not iterated by
    // the Qt event loop in this configuration
    gstBusTicker_.start();

    return true;
}

void
VoiceRecorder::stopGstPipeline()
{
    gstBusTicker_.stop();
    if (gstBus_) {
        gst_object_unref(gstBus_);
        gstBus_ = nullptr;
    }
    if (gstPipeline_) {
        gst_element_set_state(gstPipeline_, GST_STATE_NULL);
        gst_object_unref(gstPipeline_);
        gstPipeline_ = nullptr;
    }
}

void
VoiceRecorder::handleGstError(const QString &message)
{
    stopGstPipeline();
    if (!recording_)
        return;
    if (stopPending_) {
        finishRecording();
        return;
    }
    recordingFailed(message);
}

void
VoiceRecorder::handleGstEos()
{
    stopGstPipeline();
    if (stopPending_)
        finishRecording();
}

void
VoiceRecorder::handleGstElementMessage(GstMessage *msg)
{
    const GstStructure *s = gst_message_get_structure(msg);
    if (!s || !gst_structure_has_name(s, "level"))
        return;

    const GValue *rmsArr = gst_structure_get_value(s, "rms");
    if (!rmsArr || !GST_VALUE_HOLDS_ARRAY(rmsArr))
        return;
    const guint n = gst_value_array_get_size(rmsArr);
    if (n == 0)
        return;

    // level posts dBFS values, convert the first channel to a linear 0-1
    // amplitude (boosted like the Qt level meter, for consistent visuals)
    const GValue *v    = gst_value_array_get_value(rmsArr, 0);
    const double db    = g_value_get_double(v);
    const double lin   = std::pow(10.0, db / 20.0);
    const double amp   = std::clamp(lin * 4.0, 0.0, 1.0);

    levels_.push_back(amp);
    while (levels_.size() > MAX_RECORDING_MS / 100)
        levels_.pop_front();

    gstGotData_ = true;
    emit liveLevelsChanged();
}

void
VoiceRecorder::pollGstBus()
{
    if (!gstBus_)
        return;

    // drain everything that is pending right now; gst_bus_pop() is
    // non-blocking. Dispatching a message can tear the pipeline down (an
    // error or the final EOS on stop), the loop condition rechecks that
    // before every pop so the bus pointer is never used after free.
    while (gstBus_) {
        GstMessage *msg = gst_bus_pop(gstBus_);
        if (!msg)
            break;

        gstBusMessagesSeen_++;
        dispatchGstMessage(msg);
        gst_message_unref(msg);
    }
}

void
VoiceRecorder::dispatchGstMessage(GstMessage *msg)
{
    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
        GError *err = nullptr;
        gchar *dbg  = nullptr;
        gst_message_parse_error(msg, &err, &dbg);
        const QString message = err ? QString::fromUtf8(err->message)
                                    : QStringLiteral("unknown GStreamer error");
        if (dbg)
            nhlog::ui()->debug("VoiceRecorder: GStreamer error debug: {}", dbg);
        g_clear_error(&err);
        g_free(dbg);
        handleGstError(message);
        break;
    }
    case GST_MESSAGE_WARNING: {
        GError *err = nullptr;
        gchar *dbg  = nullptr;
        gst_message_parse_warning(msg, &err, &dbg);
        nhlog::ui()->warn("VoiceRecorder: GStreamer warning: {} ({})",
                          err ? err->message : "unknown warning",
                          dbg ? dbg : "no debug info");
        g_clear_error(&err);
        g_free(dbg);
        break;
    }
    case GST_MESSAGE_STATE_CHANGED:
        // only the pipeline itself, not every element inside it
        if (gstPipeline_ && GST_MESSAGE_SRC(msg) == GST_OBJECT_CAST(gstPipeline_)) {
            GstState old  = GST_STATE_NULL;
            GstState cur  = GST_STATE_NULL;
            GstState pend = GST_STATE_VOID_PENDING;
            gst_message_parse_state_changed(msg, &old, &cur, &pend);
            nhlog::ui()->info("VoiceRecorder: GStreamer pipeline state {} -> {}",
                              gst_element_state_get_name(old),
                              gst_element_state_get_name(cur));
            if (cur == GST_STATE_PLAYING)
                gstWasPlaying_ = true;
        }
        break;
    case GST_MESSAGE_EOS:
        handleGstEos();
        break;
    case GST_MESSAGE_ELEMENT:
        handleGstElementMessage(msg);
        break;
    default:
        break;
    }
}

#else

const char *
VoiceRecorder::engineName(Engine e)
{
    switch (e) {
    case Engine::GStreamer:
        return "GStreamer";
    case Engine::QtOpus:
        return "Qt";
    case Engine::QtWav:
        return "WAV";
    case Engine::None:
        break;
    }
    return "?";
}

bool
VoiceRecorder::startGst()
{
    engineFailureReason_ = QStringLiteral("GStreamer: not available in this build");
    return false;
}

void
VoiceRecorder::stopGstPipeline() {}

#endif

bool
VoiceRecorder::startQtOpus()
{
    if (!session_) {
        session_    = std::make_unique<QMediaCaptureSession>();
        audioInput_ = std::make_unique<QAudioInput>();
        recorder_   = std::make_unique<QMediaRecorder>();

        session_->setAudioInput(audioInput_.get());
        session_->setRecorder(recorder_.get());

        connect(recorder_.get(),
                &QMediaRecorder::errorOccurred,
                this,
                [this](QMediaRecorder::Error, const QString &errorString) {
                    if (!recording_)
                        return;
                    if (stopPending_) {
                        // the stop is already in progress, finish what we have
                        finishRecording();
                        return;
                    }
                    if (elapsedMs_ < 2000) {
                        // backend is broken, try the next engine
                        recordingFailed(errorString);
                        return;
                    }
                    setError(errorString);
                    cancelRecording();
                });
    }

    audioInput_->setDevice(QMediaDevices::defaultAudioInput());
    audioInput_->setVolume(1.0);

    QMediaFormat format(QMediaFormat::Ogg);
    format.setAudioCodec(QMediaFormat::AudioCodec::Opus);
    recorder_->setMediaFormat(format);
    recorder_->setOutputLocation(QUrl::fromLocalFile(outputPath_));

    recorder_->record();
    if (recorder_->recorderState() == QMediaRecorder::StoppedState &&
        recorder_->error() != QMediaRecorder::NoError) {
        nhlog::ui()->warn("VoiceRecorder: QMediaRecorder refused to record: {}",
                          recorder_->errorString().toStdString());
        engineFailureReason_ = recorder_->errorString().isEmpty()
                                 ? QStringLiteral("Qt: the recorder refused to record")
                                 : QStringLiteral("Qt: %1").arg(recorder_->errorString());
        cleanupOpusSession();
        return false;
    }

    qtGotData_ = false;
    startLevelMeter();
    return true;
}

// Writes a canonical 44-byte PCM WAV header. Called once with placeholder
// sizes before the capture starts, and again with the real sizes (and the
// format the device actually delivered) once the recording has finished.
// audioFormat is the WAV format id of the data: 1 for integer PCM, 3 for
// IEEE float samples (QAudioSource can fall back to Float; claiming PCM
// for float data would decode as garbage). Without the RIFF/WAVE magic
// nothing can play or transcode the raw capture.
static void
writeWavHeader(QFile *f,
               int audioFormat,
               int sampleRate,
               int channels,
               int bitsPerSample,
               quint32 riffSize,
               quint32 dataSize)
{
    const int bytesPerSample = std::max(1, bitsPerSample / 8);

    QDataStream out(f);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << riffSize;
    out.writeRawData("WAVE", 4);
    out.writeRawData("fmt ", 4);
    out << quint32(16); // size of the fmt chunk
    out << quint16(static_cast<quint16>(audioFormat));
    out << quint16(static_cast<quint16>(channels));
    out << quint32(static_cast<quint32>(sampleRate));
    out << quint32(static_cast<quint32>(sampleRate * channels * bytesPerSample));
    out << quint16(static_cast<quint16>(channels * bytesPerSample)); // block align
    out << quint16(static_cast<quint16>(bitsPerSample));
    out.writeRawData("data", 4);
    out << dataSize;
}

// Reads the data chunk of a finished WAV file and returns its peak and
// RMS amplitude (0.0 - 1.0) plus the number of samples found. Used for
// diagnostics and to flag recordings that are digitally silent (muted
// microphone, broken system sound routing), which would otherwise be
// indistinguishable from a recorder bug. audioFormat is the WAV format
// id (1 = integer PCM, 3 = IEEE float), matching the file header.
static void
wavPcmStats(const QString &path,
            int audioFormat,
            int bitsPerSample,
            double *peak,
            double *rms,
            qint64 *samples)
{
    *peak = 0.0;
    *rms  = 0.0;
    *samples = 0;

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return;
    if (f.size() <= 44)
        return;
    f.skip(44);

    const int bytesPerSample = std::max(1, bitsPerSample / 8);
    double sumSquares        = 0.0;
    qint64 count             = 0;
    QByteArray buf;
    while (!f.atEnd()) {
        buf = f.read(1 << 16);
        if (buf.isEmpty())
            break;
        // drop a trailing partial sample (never expected, but be safe)
        const int usable = static_cast<int>(buf.size() / bytesPerSample * bytesPerSample);
        for (int i = 0; i + bytesPerSample <= usable; i += bytesPerSample) {
            double s = 0.0;
            if (audioFormat == 3) {
                float v;
                std::memcpy(&v, buf.constData() + i, sizeof(v));
                if (!std::isfinite(v))
                    continue;
                s = static_cast<double>(v);
            } else {
                switch (bitsPerSample) {
                case 8: {
                    // WAV stores 8-bit samples unsigned
                    s = (static_cast<quint8>(buf[i]) - 128) / 128.0;
                    break;
                }
                case 16: {
                    int16_t v;
                    std::memcpy(&v, buf.constData() + i, sizeof(v));
                    s = static_cast<double>(v) / 32768.0;
                    break;
                }
                case 32: {
                    qint32 v;
                    std::memcpy(&v, buf.constData() + i, sizeof(v));
                    s = static_cast<double>(v) / 2147483648.0;
                    break;
                }
                default:
                    return;
                }
            }
            s = std::clamp(s, -1.0, 1.0);
            *peak = std::max(*peak, std::abs(s));
            sumSquares += s * s;
            count++;
        }
    }

    *samples = count;
    if (count > 0)
        *rms = std::sqrt(sumSquares / static_cast<double>(count));
}

bool
VoiceRecorder::startQtWav()
{
    QAudioDevice input = QMediaDevices::defaultAudioInput();
    if (input.isNull()) {
        engineFailureReason_ = QStringLiteral("no microphone found");
        setError(tr("No microphone found."));
        return false;
    }

    QAudioFormat fmt;
    fmt.setSampleRate(48000);
    fmt.setChannelCount(1);
    fmt.setSampleFormat(QAudioFormat::Int16);

    auto file = std::make_unique<QFile>(outputPath_);
    if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        engineFailureReason_ =
          QStringLiteral("could not create the recording file: %1").arg(file->errorString());
        setError(tr("Could not create recording file: %1").arg(file->errorString()));
        return false;
    }

    // Write a valid WAV header right away (magic + requested format, sizes
    // still zero); finishRecording rewrites it with the real sizes and the
    // format the device actually delivered.
    writeWavHeader(file.get(), 1, fmt.sampleRate(), fmt.channelCount(), 16, 0, 0);

    levelSource_ = std::make_unique<QAudioSource>(input, fmt, this);
    wavDevice_   = std::move(file);
    // push mode: QAudioSource writes the PCM data into our file directly
    levelSource_->start(wavDevice_.get());
    if (levelSource_->error() != QAudio::Error::NoError) {
        engineFailureReason_ =
          QStringLiteral("could not start the audio source (error %1)").arg(levelSource_->error());
        setError(tr("Could not start recording: %1").arg(levelSource_->error()));
        levelSource_.reset();
        wavDevice_.reset();
        return false;
    }

    connect(levelSource_.get(), &QAudioSource::stateChanged, this, [this]() {
        if (stopPending_ && recording_ && engine_ == Engine::QtWav)
            finishRecording();
    });

    // remember the format the device actually delivered (QAudioSource may
    // fall back to the nearest supported one)
    const QAudioFormat actual = levelSource_->format();
    wavSampleRate_ = actual.sampleRate() > 0 ? actual.sampleRate() : fmt.sampleRate();
    wavChannels_   = actual.channelCount() > 0 ? actual.channelCount() : fmt.channelCount();
    switch (actual.sampleFormat()) {
    case QAudioFormat::UInt8:
        wavBitsPerSample_ = 8;
        wavAudioFormat_   = 1;
        break;
    case QAudioFormat::Int32:
        wavBitsPerSample_ = 32;
        wavAudioFormat_   = 1;
        break;
    case QAudioFormat::Float:
        wavBitsPerSample_ = 32;
        wavAudioFormat_   = 3; // IEEE float, must not be claimed as integer PCM
        break;
    case QAudioFormat::Int16:
    default:
        wavBitsPerSample_ = 16;
        wavAudioFormat_   = 1;
        break;
    }
    nhlog::ui()->info("VoiceRecorder: QAudioSource delivered {} Hz, {} channel(s), {} bits (wav format {})",
                      wavSampleRate_,
                      wavChannels_,
                      wavBitsPerSample_,
                      wavAudioFormat_);

    qtGotData_ = false;
    return true;
}

void
VoiceRecorder::cleanupOpusSession()
{
    if (recorder_) {
        disconnect(recorder_.get(), nullptr, this, nullptr);
        recorder_->stop();
        recorder_.reset();
    }
    audioInput_.reset();
    session_.reset();
}

void
VoiceRecorder::stopInternalSources()
{
    stopLevelMeter();
    elapsedTicker_.stop();
    maxLengthTimer_.stop();
    startWatchdog_.stop();
}

#ifdef VOICE_GSTREAMER
// wavparse exposes its source pad only once it has parsed the RIFF
// header, so the encoder chain is linked from the pad-added callback
static void
voice_tx_pad_added(GstElement *demuxer, GstPad *newpad, gpointer user_data)
{
    Q_UNUSED(demuxer);
    auto *conv    = static_cast<GstElement *>(user_data);
    GstPad *sinkp = gst_element_get_static_pad(conv, "sink");
    if (!sinkp)
        return;
    if (!gst_pad_is_linked(sinkp))
        gst_pad_link(newpad, sinkp);
    gst_object_unref(sinkp);
}

void
VoiceRecorder::teardownTxPipeline()
{
    txBusTicker_.stop();
    txWatchdog_.stop();
    if (txBus_) {
        gst_object_unref(txBus_);
        txBus_ = nullptr;
    }
    if (txPipeline_) {
        gst_element_set_state(txPipeline_, GST_STATE_NULL);
        gst_object_unref(txPipeline_);
        txPipeline_ = nullptr;
    }
}

void
VoiceRecorder::finishWavTranscode(bool ok)
{
    if (!txPipeline_)
        return;
    teardownTxPipeline();

    if (!hasRecording_) {
        // the recording was sent or discarded while the encoding was
        // running; the send path already took the WAV file, just clean up
        QFile::remove(txOutputPath_);
        txOutputPath_.clear();
        return;
    }

    const qint64 txSize = QFileInfo(txOutputPath_).size();
    if (ok && txSize > 512) {
        nhlog::ui()->info("VoiceRecorder: Ogg/Opus encoding finished ({} bytes), using it for the voice message",
                          txSize);
        QFile::remove(outputPath_);
        recordedFile_ = QUrl::fromLocalFile(txOutputPath_);
        // recordedFile, waveform and duration share one change signal;
        // re-emit it so the preview picks up the Ogg file
        emit hasRecordingChanged();
    } else {
        QFile::remove(txOutputPath_);
        nhlog::ui()->warn("VoiceRecorder: Ogg/Opus encoding produced no usable file (ok: {}), keeping the WAV recording",
                          ok);
    }
    txOutputPath_.clear();
}

void
VoiceRecorder::abortWavTranscode()
{
    if (!txPipeline_)
        return;
    teardownTxPipeline();
    QFile::remove(txOutputPath_);
    txOutputPath_.clear();
    nhlog::ui()->info("VoiceRecorder: pending Ogg/Opus encoding aborted");
}

void
VoiceRecorder::pollTxBus()
{
    // drain everything that is pending right now; dispatching a message
    // can tear the pipeline down (EOS or an error), the loop condition
    // rechecks that before every pop so the bus pointer is never used
    // after free
    while (txBus_) {
        GstMessage *msg = gst_bus_pop(txBus_);
        if (!msg)
            break;

        const GstMessageType type = GST_MESSAGE_TYPE(msg);
        if (type == GST_MESSAGE_ERROR) {
            GError *err = nullptr;
            gchar *dbg  = nullptr;
            gst_message_parse_error(msg, &err, &dbg);
            nhlog::ui()->warn("VoiceRecorder: Ogg/Opus encoding error: {} ({})",
                              err ? err->message : "unknown error",
                              dbg ? dbg : "no debug info");
            g_clear_error(&err);
            g_free(dbg);
        }
        gst_message_unref(msg);

        if (type == GST_MESSAGE_EOS) {
            finishWavTranscode(true);
            return;
        }
        if (type == GST_MESSAGE_ERROR) {
            finishWavTranscode(false);
            return;
        }
    }
}
#endif

bool
VoiceRecorder::startWavTranscode()
{
#ifdef VOICE_GSTREAMER
    if (!gst_is_initialized()) {
        nhlog::ui()->info("VoiceRecorder: GStreamer is not initialized, keeping the WAV recording");
        return false;
    }

    static const char *const neededElements[] = {"filesrc", "wavparse", "audioconvert",
                                                 "audioresample", "opusenc", "oggmux", "filesink"};
    for (const char *f : neededElements) {
        GstElementFactory *factory = gst_element_factory_find(f);
        if (!factory) {
            nhlog::ui()->info("VoiceRecorder: GStreamer has no {}, keeping the WAV recording", f);
            return false;
        }
        gst_object_unref(factory);
    }

    if (!outputPath_.endsWith(QLatin1String(".wav")))
        return false;
    txOutputPath_ = outputPath_.chopped(4) + QStringLiteral(".ogg");
    QFile::remove(txOutputPath_);

    GstElement *pipeline = gst_pipeline_new("nheko-voice-transcode");
    GstElement *src      = gst_element_factory_make("filesrc", nullptr);
    GstElement *demux    = gst_element_factory_make("wavparse", nullptr);
    GstElement *conv     = gst_element_factory_make("audioconvert", nullptr);
    GstElement *res      = gst_element_factory_make("audioresample", nullptr);
    GstElement *enc      = gst_element_factory_make("opusenc", nullptr);
    GstElement *mux      = gst_element_factory_make("oggmux", nullptr);
    GstElement *sink     = gst_element_factory_make("filesink", nullptr);
    if (!pipeline || !src || !demux || !conv || !res || !enc || !mux || !sink) {
        // elements not added to a bin are leaked here, which is acceptable
        // for an out-of-memory edge case
        nhlog::ui()->warn("VoiceRecorder: could not create the Ogg/Opus encoding elements");
        if (pipeline)
            gst_object_unref(pipeline);
        txOutputPath_.clear();
        return false;
    }

    gst_bin_add_many(GST_BIN(pipeline), src, demux, conv, res, enc, mux, sink, nullptr);
    g_object_set(src, "location", outputPath_.toUtf8().constData(), nullptr);
    g_object_set(sink, "location", txOutputPath_.toUtf8().constData(), nullptr);
    g_object_set(enc, "bitrate", 48000, nullptr);

    // filesrc ! wavparse, then wavparse ! audioconvert ! audioresample !
    // opusenc ! oggmux ! filesink (linked from the pad-added callback)
    if (!gst_element_link(src, demux) ||
        !gst_element_link_many(conv, res, enc, mux, sink, nullptr)) {
        nhlog::ui()->warn("VoiceRecorder: could not link the Ogg/Opus encoding pipeline");
        gst_object_unref(pipeline);
        txOutputPath_.clear();
        return false;
    }
    g_signal_connect(demux, "pad-added", G_CALLBACK(voice_tx_pad_added), conv);

    GstBus *bus = gst_element_get_bus(pipeline);
    if (!bus) {
        nhlog::ui()->warn("VoiceRecorder: the Ogg/Opus encoding pipeline has no bus");
        gst_object_unref(pipeline);
        txOutputPath_.clear();
        return false;
    }

    txPipeline_ = pipeline;
    txBus_      = bus;

    txWatchdog_.setInterval(TX_TIMEOUT_BASE_MS + static_cast<int>(recordedDurationMs_ / 4));
    txBusTicker_.start();
    txWatchdog_.start();

    nhlog::ui()->info("VoiceRecorder: encoding the recording to Ogg/Opus in the background");
    return true;
#else
    return false;
#endif
}

void
VoiceRecorder::stopRecording()
{
    if (!recording_ || stopPending_)
        return;

    stopPending_ = true;
    elapsedMs_   = recordClock_.elapsed();
    startWatchdog_.stop();

    switch (engine_) {
    case Engine::GStreamer:
#ifdef VOICE_GSTREAMER
        if (gstPipeline_) {
            // request a clean end of stream, then finalize when the bus
            // delivers the EOS message
            stopWatchdog_.start();
            gst_element_send_event(gstPipeline_, gst_event_new_eos());
            return;
        }
#endif
        finishRecording();
        break;
    case Engine::QtOpus:
        stopInternalSources();
        if (recorder_) {
            stopWatchdog_.start();
            connect(recorder_.get(),
                    &QMediaRecorder::recorderStateChanged,
                    this,
                    [this](QMediaRecorder::RecorderState state) {
                        if (state == QMediaRecorder::StoppedState && stopPending_)
                            finishRecording();
                    });
            recorder_->stop();
            // if the recorder was already stopped, no state change arrives
            if (recorder_ && recorder_->recorderState() == QMediaRecorder::StoppedState)
                finishRecording();
        } else {
            finishRecording();
        }
        break;
    case Engine::QtWav:
        if (levelSource_ && levelSource_->state() != QAudio::State::StoppedState) {
            stopWatchdog_.start();
            levelSource_->stop();
        } else {
            finishRecording();
        }
        return;
    case Engine::None:
        return;
    }
}

void
VoiceRecorder::finishRecording()
{
    if (!stopPending_)
        return;
    stopPending_ = false;
    startWatchdog_.stop();
    stopWatchdog_.stop();
    elapsedTicker_.stop();
    maxLengthTimer_.stop();

    switch (engine_) {
    case Engine::GStreamer: {
#ifdef VOICE_GSTREAMER
        stopGstPipeline();
        recordedDurationMs_ = elapsedMs_;
        recordedFile_       = QUrl::fromLocalFile(outputPath_);
        recordedWaveform_   = computeWaveformFromLevels();

        qint64 size = 0;
        if (QFile f(outputPath_); f.open(QIODevice::ReadOnly)) {
            size = f.size();
        }
        nhlog::ui()->info("VoiceRecorder: GStreamer recording finished ({} ms, {} bytes)",
                          recordedDurationMs_,
                          size);
#endif
        // the level elements feed levels_ while recording; an empty or flat
        // buffer means the pipeline never saw any audible input
        QString meterInfo;
        if (levels_.empty()) {
            recordingSilent_ = false;
            meterInfo        = QStringLiteral("level elements: no data");
        } else {
            const double maxLevel = *std::max_element(levels_.begin(), levels_.end());
            recordingSilent_ = maxLevel < 0.01;
            meterInfo        = QStringLiteral("level elements: %1 ticks, max %2%")
                            .arg(levels_.size())
                            .arg(std::lround(maxLevel * 100.0));
        }
        const auto defaultInput = QMediaDevices::defaultAudioInput();
        recordingDiagnostics_ =
          QStringLiteral("engine: GStreamer (autoaudiosrc) | input: %1 | %2 | captured: %3 ms")
            .arg(defaultInput.isNull() ? QStringLiteral("none")
                                       : QStringLiteral("\"%1\"").arg(defaultInput.description()))
            .arg(meterInfo)
            .arg(recordedDurationMs_);
        break;
    }
    case Engine::QtOpus: {
        if (recorder_) {
            recordedDurationMs_ = recorder_->duration() > 0 ? recorder_->duration() : elapsedMs_;
            auto location       = recorder_->actualLocation();
            recordedFile_       = location.isValid() ? location : QUrl::fromLocalFile(outputPath_);

            // QMediaRecorder has been seen to advance its duration without
            // writing any microphone samples on some backends; the mismatch
            // in the log identifies that failure mode
            if (recorder_->duration() <= 0 && elapsedMs_ > 0)
                nhlog::ui()->warn("VoiceRecorder: the recorder reported no duration for a {} ms recording",
                                  elapsedMs_);
        } else {
            recordedDurationMs_ = elapsedMs_;
            recordedFile_       = QUrl::fromLocalFile(outputPath_);
        }

        recordedWaveform_ = computeWaveformFromLevels();
        stopInternalSources();
        cleanupOpusSession();

        nhlog::ui()->info("VoiceRecorder: Qt Opus recording finished ({} ms)",
                          recordedDurationMs_);

        // levels come from the dedicated level meter running in parallel;
        // a flat buffer means the microphone delivered nothing audible
        QString meterInfo;
        if (levels_.empty()) {
            recordingSilent_ = false;
            meterInfo        = QStringLiteral("level meter: no data");
        } else {
            const double maxLevel = *std::max_element(levels_.begin(), levels_.end());
            recordingSilent_ = maxLevel < 0.01;
            meterInfo        = QStringLiteral("level meter: %1 ticks, max %2%")
                            .arg(levels_.size())
                            .arg(std::lround(maxLevel * 100.0));
        }
        const auto defaultInput = QMediaDevices::defaultAudioInput();
        recordingDiagnostics_ =
          QStringLiteral("engine: Qt recorder (QMediaRecorder) | input: %1 | %2 | file: %3 ms")
            .arg(defaultInput.isNull() ? QStringLiteral("none")
                                       : QStringLiteral("\"%1\"").arg(defaultInput.description()))
            .arg(meterInfo)
            .arg(recordedDurationMs_);
        break;
    }
    case Engine::QtWav: {
        recordedDurationMs_ = elapsedMs_;

        // rewrite the WAV header now that we know the final size, with the
        // format the device actually delivered; startQtWav already wrote the
        // RIFF/WAVE magic, this only refreshes sizes and format fields
        if (wavDevice_) {
            if (auto f = qobject_cast<QFile *>(wavDevice_.get()); f && f->isOpen()) {
                const qint64 dataSize = std::max<qint64>(0, f->size() - 44);
                f->seek(0);
                writeWavHeader(f,
                               wavAudioFormat_,
                               wavSampleRate_,
                               wavChannels_,
                               wavBitsPerSample_,
                               static_cast<quint32>(f->size() - 8),
                               static_cast<quint32>(dataSize));
                f->close();
            }
            wavDevice_.reset();
        }

        recordedFile_     = QUrl::fromLocalFile(outputPath_);
        recordedWaveform_ = computeWaveformFromWav(outputPath_);
        stopInternalSources();

        // exact silence check straight from the captured PCM
        double peak = 0.0, rms = 0.0;
        qint64 samples = 0;
        wavPcmStats(outputPath_, wavAudioFormat_, wavBitsPerSample_, &peak, &rms, &samples);
        nhlog::ui()->info("VoiceRecorder: Qt WAV recording finished ({} ms, {} samples, peak {:.4f}, rms {:.4f})",
                          recordedDurationMs_,
                          samples,
                          peak,
                          rms);
        recordingSilent_ = samples > 0 && peak < 0.01;

        const auto defaultInput = QMediaDevices::defaultAudioInput();
        recordingDiagnostics_ =
          QStringLiteral("engine: raw capture (QAudioSource) | input: %1 | peak %2, rms %3, %4 samples (%5 Hz, %6 ch, %7 bit)")
            .arg(defaultInput.isNull() ? QStringLiteral("none")
                                       : QStringLiteral("\"%1\"").arg(defaultInput.description()))
            .arg(peak, 0, 'f', 4)
            .arg(rms, 0, 'f', 4)
            .arg(samples)
            .arg(wavSampleRate_)
            .arg(wavChannels_)
            .arg(wavBitsPerSample_);

        // The preview is usable right away (the WAV is complete). While it
        // is shown, encode the raw PCM to Ogg/Opus in the background; on
        // success recordedFile switches to the much smaller Ogg file,
        // otherwise the WAV is sent as-is.
        startWavTranscode();
        break;
    }
    case Engine::None:
        return;
    }

    levelSource_.reset();
    levelDevice_    = nullptr;

    // diagnostics for the composer (and the log), and the silence memory
    // that pushes engines which cannot hear the microphone to the back of
    // the list
    markEngineSilence(engine_, recordingSilent_);
    if (!recordingDiagnostics_.isEmpty())
        nhlog::ui()->info("VoiceRecorder: {}", recordingDiagnostics_.toStdString());

    // remember which engine delivered the goods, so the next recording can
    // start with it right away instead of walking the list again
    lastGoodEngine_ = engine_;
    engine_         = Engine::None;
    recording_      = false;
    hasRecording_   = true;

    emit recordingChanged();
    emit elapsedMsChanged();
    emit hasRecordingChanged();
}

void
VoiceRecorder::resetToIdle(bool deleteFile)
{
#ifdef VOICE_GSTREAMER
    // a pending background encoding has no purpose once the recording is
    // gone, and must not emit anything on top of the reset
    abortWavTranscode();
#endif
    if (deleteFile && !outputPath_.isEmpty())
        QFile::remove(outputPath_);

    stopInternalSources();
    switch (engine_) {
    case Engine::GStreamer:
#ifdef VOICE_GSTREAMER
        stopGstPipeline();
#endif
        break;
    case Engine::QtOpus:
        cleanupOpusSession();
        break;
    case Engine::QtWav:
        levelSource_.reset();
        wavDevice_.reset();
        break;
    case Engine::None:
        break;
    }
    levelSource_.reset();
    levelDevice_ = nullptr;

    outputPath_.clear();
    recordedFile_       = QUrl();
    recordedWaveform_.clear();
    recordedDurationMs_ = 0;
    elapsedMs_          = 0;
    levels_.clear();
    levelBuffer_.clear();
    stopPending_          = false;
    recordingSilent_      = false;
    recordingDiagnostics_.clear();
    engines_.clear();
    engineTry_         = 0;
    recordClock_.invalidate();

    const bool wasRecording = recording_;
    recording_              = false;
    hasRecording_           = false;
    engine_                 = Engine::None;
    if (wasRecording)
        emit recordingChanged();
    emit elapsedMsChanged();
    emit hasRecordingChanged();
}

void
VoiceRecorder::cancelRecording()
{
    if (!recording_)
        return;

    if (engine_ == Engine::QtOpus && recorder_) {
        disconnect(recorder_.get(), nullptr, this, nullptr);
        recorder_->stop();
    }
    resetToIdle(true);
}

void
VoiceRecorder::discardPreview()
{
    if (!hasRecording_)
        return;
    resetToIdle(true);
}

QVariantList
VoiceRecorder::computeWaveformFromLevels() const
{
    QVariantList out;
    if (levels_.empty()) {
        // no level data at all, produce a single mid bar so the bubble looks sane
        out.push_back(512);
        return out;
    }

    // Downsample the level buffer to at most MAX_WAVEFORM_POINTS points, so
    // the waveform keeps a sane size in the Matrix event and in the composer
    // no matter how long the recording is. Longer buckets are averaged.
    const auto total  = levels_.size();
    const auto points = std::min<std::size_t>(MAX_WAVEFORM_POINTS, total);

    if (points == total)
        return normalizeWaveform(levels_);

    std::vector<double> buckets;
    buckets.reserve(points);
    for (std::size_t p = 0; p < points; p++) {
        const auto b = p * total / points;
        auto e       = (p + 1) * total / points;
        if (e <= b)
            e = b + 1;
        if (e > total)
            e = total;

        double sum = 0.0;
        int n      = 0;
        for (auto it = levels_.begin() + static_cast<std::ptrdiff_t>(b);
             it != levels_.begin() + static_cast<std::ptrdiff_t>(e); ++it) {
            sum += *it;
            n++;
        }
        if (n > 0)
            buckets.push_back(sum / n);
    }

    return normalizeWaveform(buckets);
}

QVariantList
VoiceRecorder::computeWaveformFromWav(const QString &path) const
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return computeWaveformFromLevels();

    static constexpr int WAV_HEADER_SIZE = 44;
    if (f.size() <= WAV_HEADER_SIZE)
        return computeWaveformFromLevels();

    f.skip(WAV_HEADER_SIZE);

    const qint64 totalSamples = (f.size() - WAV_HEADER_SIZE) / static_cast<qint64>(sizeof(int16_t));
    const auto bucketCount    = std::min<std::size_t>(
      MAX_WAVEFORM_POINTS, std::max<std::size_t>(1, static_cast<std::size_t>(recordedDurationMs_ / 100)));
    const auto perBucket = std::max<qint64>(1, totalSamples / static_cast<qint64>(bucketCount));

    std::vector<double> buckets;
    buckets.reserve(bucketCount);

    const qint64 chunk = std::min<qint64>(perBucket, 1 << 16) * static_cast<qint64>(sizeof(int16_t));
    QByteArray buf;
    for (std::size_t b = 0; b < bucketCount; b++) {
        double sumSquares = 0.0;
        qint64 n          = 0;
        qint64 got        = 0;
        while (n < perBucket) {
            const qint64 toRead = std::min<qint64>(perBucket - n, chunk / static_cast<qint64>(sizeof(int16_t)));
            buf.resize(static_cast<int>(toRead * static_cast<qint64>(sizeof(int16_t))));
            got = f.read(buf.data(), buf.size());
            if (got <= 0)
                break;
            const auto count = got / static_cast<qint64>(sizeof(int16_t));
            for (qint64 i = 0; i < count; i++) {
                int16_t sample;
                std::memcpy(&sample, buf.constData() + i * sizeof(int16_t), sizeof(int16_t));
                const auto s = static_cast<double>(sample) / 32768.0;
                sumSquares += s * s;
            }
            n += count;
        }
        buckets.push_back(n > 0 ? std::sqrt(sumSquares / static_cast<double>(n)) : 0.0);
        if (got <= 0)
            break;
    }

    return normalizeWaveform(buckets);
}

template<typename Container>
QVariantList
VoiceRecorder::normalizeWaveform(const Container &levels) const
{
    QVariantList out;
    if (levels.empty()) {
        out.push_back(512);
        return out;
    }

    const double peak = *std::max_element(levels.begin(), levels.end());
    out.reserve(static_cast<int>(levels.size()));
    for (const auto &l : levels) {
        // normalize by the peak amplitude so quiet mics still show a nice
        // shape, but keep a small floor so silence isn't rendered as nothing
        const auto v = peak > 0.0 ? l / peak : 0.0;
        out.push_back(std::max(30, static_cast<int>(std::round(v * 1024.0))));
    }
    return out;
}
