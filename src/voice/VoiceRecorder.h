// SPDX-FileCopyrightText: Nheko Contributors
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QQmlEngine>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariantList>

#include <deque>
#include <memory>
#include <vector>

#ifdef VOICE_GSTREAMER
#include <gst/gst.h>
#endif

class QAudioInput;
class QAudioSource;
class QIODevice;
class QMediaCaptureSession;
class QMediaRecorder;

//! Records audio from the default microphone and encodes it as an
//! Ogg/Opus file, like the voice messages of other messengers.
//!
//! Three recording engines are tried in order until one produces audio:
//!   1. Qt Multimedia (QMediaCaptureSession with Ogg/Opus) - the standard
//!      path: small files, encoded by the platform, and the only engine
//!      whose recordings have been verified end-to-end on real devices
//!      (local preview, remote playback),
//!   2. Qt WAV (raw QAudioSource capture) - fallback for backends where
//!      QMediaRecorder has been observed to advance its duration while
//!      silently capturing nothing, which cannot be told apart from a
//!      quiet speaker. Its uncompressed PCM is transcoded to Ogg/Opus with
//!      GStreamer in the background once the recording is finished, or
//!      kept as WAV when no GStreamer encoder is available,
//!   3. GStreamer (autoaudiosrc ! ... ! opusenc ! oggmux) as the last
//!      resort, for systems where Qt Multimedia has no usable capture
//!      backend at all.
//! Failures are never silent: the last error message is exposed as the
//! @p error property and shown in the composer, and every engine switch
//! is logged. Recordings that contain digital silence are flagged with
//! the @p recordingSilent property, so a muted microphone or a broken
//! system sound setup is not mistaken for a recorder bug.
//!
//! The recording process is a small state machine:
//!   Idle -> Recording -> Preview(hasRecording) -> (send/discard) -> Idle
//! The QML side switches the composer UI accordingly.
class VoiceRecorder final : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(VoiceRecorder)
    QML_SINGLETON

    //! True while a recording is in progress.
    Q_PROPERTY(bool recording READ recording NOTIFY recordingChanged)
    //! True when a finished recording is waiting to be sent or discarded.
    Q_PROPERTY(bool hasRecording READ hasRecording NOTIFY hasRecordingChanged)
    //! Milliseconds elapsed in the current recording.
    Q_PROPERTY(qint64 elapsedMs READ elapsedMs NOTIFY elapsedMsChanged)
    //! Rolling amplitude values (0.0 - 1.0) of the current recording,
    //! used to draw the live waveform while recording.
    Q_PROPERTY(QVariantList liveLevels READ liveLevels NOTIFY liveLevelsChanged)
    //! Local file of the last finished recording.
    Q_PROPERTY(QUrl recordedFile READ recordedFile NOTIFY hasRecordingChanged)
    //! Duration in ms of the last finished recording.
    Q_PROPERTY(qint64 recordedDurationMs READ recordedDurationMs NOTIFY hasRecordingChanged)
    //! Normalized waveform (0 - 1024) of the last finished recording,
    //! ready to be sent with the voice message.
    Q_PROPERTY(QVariantList recordedWaveform READ recordedWaveform NOTIFY hasRecordingChanged)
    //! True when the last finished recording contains no audible audio
    //! (digital silence). Surfaced in the composer so a muted microphone
    //! or a broken system sound setup is not mistaken for a recorder bug.
    Q_PROPERTY(bool recordingSilent READ recordingSilent NOTIFY hasRecordingChanged)
    //! Details of how the last recording was captured (engine, input
    //! device, measured audio levels), shown next to the silence warning
    //! so a broken sound setup can be diagnosed from a screenshot.
    Q_PROPERTY(QString recordingDiagnostics READ recordingDiagnostics NOTIFY hasRecordingChanged)
    //! Last error message, empty when everything is fine.
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)

public:
    static VoiceRecorder *create(QQmlEngine *qmlEngine, QJSEngine *);
    static VoiceRecorder *instance();

    ~VoiceRecorder() override;

    bool recording() const { return recording_; }
    bool hasRecording() const { return hasRecording_; }
    qint64 elapsedMs() const { return elapsedMs_; }
    QVariantList liveLevels() const;
    QUrl recordedFile() const { return recordedFile_; }
    qint64 recordedDurationMs() const { return recordedDurationMs_; }
    QVariantList recordedWaveform() const { return recordedWaveform_; }
    bool recordingSilent() const { return recordingSilent_; }
    QString recordingDiagnostics() const { return recordingDiagnostics_; }
    QString error() const { return error_; }

    Q_INVOKABLE void startRecording();
    Q_INVOKABLE void stopRecording();
    //! Abort a running recording and throw it away.
    Q_INVOKABLE void cancelRecording();
    //! Throw away the previewed recording without sending it.
    Q_INVOKABLE void discardPreview();
    Q_INVOKABLE void clearError();

signals:
    void recordingChanged();
    void hasRecordingChanged();
    void elapsedMsChanged();
    void liveLevelsChanged();
    void errorChanged();

private:
    explicit VoiceRecorder(QObject *parent = nullptr);

    enum class Engine
    {
        None,
        GStreamer,
        QtOpus,
        QtWav,
    };

    void setError(const QString &message);
    void resetToIdle(bool deleteFile);
    void finishRecording();
    void startLevelMeter();
    void stopLevelMeter();

    void beginRecording();
    void recordingFailed(const QString &reason);
    void teardownCurrentEngine(bool deletePartialFile);
    void stopInternalSources();

    static const char *engineName(Engine e);

    //! remembers that an engine produced a digitally silent recording, so
    //! the next recording tries the other engines first
    void markEngineSilence(Engine e, bool silent);

    // GStreamer engine
    bool startGst();
    void stopGstPipeline();
#ifdef VOICE_GSTREAMER
    void handleGstError(const QString &message);
    void handleGstEos();
    void handleGstElementMessage(GstMessage *msg);
    void pollGstBus();
    void dispatchGstMessage(GstMessage *msg);

    // background WAV -> Ogg/Opus transcode of a finished QtWav recording
    void teardownTxPipeline();
    void finishWavTranscode(bool ok);
    void abortWavTranscode();
    void pollTxBus();
#endif
    //! Returns false when no GStreamer encoder is available and the WAV
    //! will be sent as-is.
    bool startWavTranscode();

    // Qt engines
    bool startQtOpus();
    bool startQtWav();
    void cleanupOpusSession();

    QVariantList computeWaveformFromLevels() const;
    QVariantList computeWaveformFromWav(const QString &path) const;
    template<typename Container>
    QVariantList normalizeWaveform(const Container &levels) const;
    QString newRecordingPath(const QString &suffix) const;

    static VoiceRecorder *instance_;
    static constexpr int MAX_RECORDING_MS     = 10 * 60 * 1000; //!< hard cap, like other messengers
    static constexpr int MAX_WAVEFORM_POINTS  = 30;             //!< points sent in the Matrix event (MSC3246 recommends at most 30)
    static constexpr int LIVE_BARS            = 40;             //!< bars shown while recording
    static constexpr int START_TIMEOUT_MS     = 4000;           //!< no audio within this -> try next engine
    static constexpr int STOP_TIMEOUT_MS      = 3000;           //!< force-finish if stopping takes longer
    static constexpr int TX_TIMEOUT_BASE_MS   = 15000;          //!< encoder timeout: 15 s + 1 s per 4 s of audio

    //! engines to try, in order (filled by startRecording)
    std::vector<Engine> engines_;
    int engineTry_ = 0;
    Engine engine_ = Engine::None;
    bool switchingEngine_ = false;
    //! engine that produced the last successful recording, tried first
    Engine lastGoodEngine_ = Engine::None;
    //! why each engine failed, shown to the user when all of them fail
    QStringList engineErrors_;
    //! failure reason of the engine that is currently being started
    QString engineFailureReason_;
    //! engines that already produced a digitally silent recording; they
    //! are tried last, so a backend that cannot hear the microphone does
    //! not shadow a working one
    std::vector<Engine> silentEngines_;

#ifdef VOICE_GSTREAMER
    GstElement *gstPipeline_   = nullptr;
    GstBus *gstBus_            = nullptr;
    QTimer gstBusTicker_; //!< polls the pipeline bus from the Qt event loop
    bool gstGotData_           = false;
    bool gstAvailable_         = false;
    bool gstChecked_           = false;
    //! bus messages drained since the pipeline was started (diagnostics)
    int gstBusMessagesSeen_    = 0;
    //! whether the pipeline ever reported reaching PLAYING (diagnostics)
    bool gstWasPlaying_        = false;

    // background WAV -> Ogg/Opus transcode of a finished QtWav recording
    GstElement *txPipeline_ = nullptr;
    GstBus *txBus_          = nullptr;
    QTimer txBusTicker_;  //!< polls the transcode bus from the Qt event loop
    QTimer txWatchdog_;   //!< keeps the WAV if the encoder stalls
    QString txOutputPath_;
#endif

    std::unique_ptr<QMediaCaptureSession> session_;
    std::unique_ptr<QAudioInput> audioInput_;
    std::unique_ptr<QMediaRecorder> recorder_;
    bool qtGotData_ = false; //!< the Qt recorder has produced audio data

    // level metering (QtOpus engine), runs in parallel to the recorder
    std::unique_ptr<QAudioSource> levelSource_;
    QIODevice *levelDevice_ = nullptr;
    std::unique_ptr<QIODevice> wavDevice_;
    QByteArray levelBuffer_;
    std::deque<double> levels_; //!< one RMS value (~0-1) per tick

    // format the QtWav engine's audio device actually delivered; QAudioSource
    // may silently fall back to something different from the requested one,
    // so the WAV header written on stop uses these values
    int wavSampleRate_    = 48000;
    int wavChannels_      = 1;
    int wavBitsPerSample_ = 16;
    //! WAV audio format id of the data actually delivered: 1 = integer PCM,
    //! 3 = IEEE float. Claiming PCM for float data would decode as garbage.
    int wavAudioFormat_ = 1;

    QElapsedTimer recordClock_;
    QTimer elapsedTicker_;
    QTimer levelTicker_;
    QTimer maxLengthTimer_;
    QTimer startWatchdog_;
    QTimer stopWatchdog_;

    QString error_;
    QString recordingDiagnostics_;
    QString outputPath_;
    QUrl recordedFile_;
    QVariantList recordedWaveform_;
    qint64 elapsedMs_          = 0;
    qint64 recordedDurationMs_ = 0;
    bool recording_            = false;
    bool hasRecording_         = false;
    bool recordingSilent_      = false;
    bool stopPending_          = false;
};
