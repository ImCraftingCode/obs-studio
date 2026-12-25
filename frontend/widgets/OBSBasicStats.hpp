#pragma once

#include <obs-frontend-api.h>
#include <obs.hpp>
#include <util/platform.h>

#include <QFrame>
#include <QPointer>
#include <QTimer>

class QLabel;
class QGridLayout;
class QProgressBar;
class QGroupBox;
class QVBoxLayout;

class OBSBasicStats : public QFrame {
	Q_OBJECT

	QLabel *fps = nullptr;
	QLabel *cpuUsage = nullptr;
	QLabel *hddSpace = nullptr;
	QLabel *recordTimeLeft = nullptr;
	QLabel *memUsage = nullptr;

	QLabel *storageStatus = nullptr;
	QLabel *storageDestination = nullptr;
	QLabel *storageProfile = nullptr;
	QProgressBar *storageWorkerQueueProgress = nullptr;
	QLabel *storageWorkerQueueText = nullptr;
	QLabel *storageWorkerInFlightText = nullptr;
	QLabel *storageFragmentPolicyText = nullptr;
	QProgressBar *storageRetainedProgress = nullptr;
	QLabel *storageRetainedText = nullptr;
	QProgressBar *storageWriterPendingProgress = nullptr;
	QLabel *storageWriterPendingText = nullptr;
	QLabel *storageWriterAllocation = nullptr;
	QLabel *storageWriterThroughput = nullptr;
	QLabel *storageWriterLatency = nullptr;
	QLabel *storageProducerWait = nullptr;
	QLabel *storageAudioPipeline = nullptr;
	QLabel *storageVideoPipeline = nullptr;
	QLabel *storageRawVideoCache = nullptr;
	QProgressBar *storageRawVideoCacheProgress = nullptr;
	QGroupBox *videoEncoderGroup = nullptr;
	QLabel *videoEncoderStatus = nullptr;
	QVBoxLayout *videoEncoderLayout = nullptr;
	QGroupBox *audioGroup = nullptr;
	QLabel *audioStatus = nullptr;
	QVBoxLayout *audioLayout = nullptr;

	QLabel *renderTime = nullptr;
	QLabel *skippedFrames = nullptr;
	QLabel *missedFrames = nullptr;
	QLabel *graphicsThreadTime = nullptr;
	QLabel *graphicsThreadWakeLateness = nullptr;
	QLabel *graphicsThreadOverruns = nullptr;
	QLabel *graphicsThreadStages = nullptr;
	struct obs_video_performance_stats firstPerformanceStats = {};

	QGridLayout *outputLayout = nullptr;

	os_cpu_usage_info_t *cpu_info = nullptr;

	QTimer timer;
	QTimer recTimeLeft;
	uint64_t num_bytes = 0;
	std::vector<long double> bitrates;

	struct OutputLabels {
		QPointer<QLabel> name;
		QPointer<QLabel> status;
		QPointer<QLabel> droppedFrames;
		QPointer<QLabel> megabytesSent;
		QPointer<QLabel> bitrate;

		uint64_t lastBytesSent = 0;
		uint64_t lastBytesSentTime = 0;

		int first_total = 0;
		int first_dropped = 0;

		void Update(obs_output_t *output, bool rec);
		void Reset(obs_output_t *output);

		long double kbps = 0.0l;
	};

	QList<OutputLabels> outputLabels;

	struct AudioStatsRow {
		QPointer<QLabel> label;
		quintptr encoderIdentity = 0;
		uint64_t lastInputSamples = 0;
		uint64_t lastPackets = 0;
		uint64_t lastBytes = 0;
		uint64_t lastSampleNs = 0;
	};
	QList<AudioStatsRow> audioStatsRows;

	struct NVENCStatsRow {
		QPointer<QWidget> container;
		QPointer<QLabel> label;
		QPointer<QProgressBar> inputProgress;
		QPointer<QProgressBar> deferredProgress;
		QPointer<QProgressBar> submissionProgress;
		QPointer<QProgressBar> inFlightProgress;
		QPointer<QProgressBar> sharedGpuProgress;
		QPointer<QProgressBar> sharedGpuMemoryProgress;
		QPointer<QProgressBar> laneProgress;
	};
	QList<NVENCStatsRow> nvencStatsRows;

	void AddOutputLabels(QString name);
	void Update();
	void UpdateStorageStats(obs_output_t *output);
	void UpdateRawVideoCache();
	void UpdateAudioStats(obs_output_t *stream, obs_output_t *record);
	void UpdateNVENCStats(obs_output_t *stream, obs_output_t *record);
	void ResetAudioStats(obs_output_t *stream, obs_output_t *record);

	bool storageSampleValid = false;
	QString storageOutputName;
	uint64_t storageLastSampleNs = 0;
	uint64_t storageLastBytesWritten = 0;
	uint64_t storageLastWriteTimeNs = 0;
	uint64_t storageLastWriteCount = 0;
	uint64_t storageLastProducerWaitNs = 0;
	uint64_t storageLastProducerWaitCount = 0;
	uint64_t storageObservedPeakWriterBytes = 0;

	virtual void closeEvent(QCloseEvent *event) override;

	static void OBSFrontendEvent(enum obs_frontend_event event, void *ptr);

public:
	OBSBasicStats(QWidget *parent = nullptr, bool closable = true);
	~OBSBasicStats();

	static void InitializeValues();

	void StartRecTimeLeft();
	void ResetRecTimeLeft();

private:
	QPointer<QObject> shortcutFilter;

private slots:
	void RecordingTimeLeft();

public slots:
	void Reset();

protected:
	virtual void showEvent(QShowEvent *event) override;
	virtual void hideEvent(QHideEvent *event) override;
};
