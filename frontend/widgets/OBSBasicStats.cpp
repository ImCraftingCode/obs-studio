#include "OBSBasicStats.hpp"

#include <widgets/OBSBasic.hpp>

#include <callback/calldata.h>
#include <callback/proc.h>
#include <util/buffered-file-serializer.h>
#include <media-io/video-io.h>

#include <qt-wrappers.hpp>

#include <QGridLayout>
#include <QLabel>
#include <QPushButton>
#include <QGroupBox>
#include <QProgressBar>
#include <QScrollArea>
#include <QVBoxLayout>

#include "moc_OBSBasicStats.cpp"

#define TIMER_INTERVAL 2000
#define REC_TIME_LEFT_INTERVAL 30000

void OBSBasicStats::OBSFrontendEvent(enum obs_frontend_event event, void *ptr)
{
	OBSBasicStats *stats = static_cast<OBSBasicStats *>(ptr);

	switch (event) {
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
		stats->StartRecTimeLeft();
		break;
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
		stats->ResetRecTimeLeft();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		// This is only reached when the non-closable (dock) stats
		// window is being cleaned up. The closable stats window is
		// already gone by this point as it's deleted on close.
		obs_frontend_remove_event_callback(OBSFrontendEvent, stats);
		break;
	default:
		break;
	}
}

static QString MakeTimeLeftText(int hours, int minutes)
{
	return QTStr("Basic.Stats.DiskFullIn.Text").arg(QString::number(hours), QString::number(minutes));
}

static QString MakeMissedFramesText(uint32_t total_lagged, uint32_t total_rendered, long double num)
{
	return QString("%1 / %2 (%3%)")
		.arg(QString::number(total_lagged), QString::number(total_rendered), QString::number(num, 'f', 1));
}

static QString FormatStorageBytes(uint64_t bytes)
{
	constexpr uint64_t KiB = 1024ULL;
	constexpr uint64_t MiB = KiB * 1024ULL;
	constexpr uint64_t GiB = MiB * 1024ULL;
	if (bytes >= GiB)
		return QString("%1 GiB").arg((long double)bytes / (long double)GiB, 0, 'f', 2);
	if (bytes >= MiB)
		return QString("%1 MiB").arg((long double)bytes / (long double)MiB, 0, 'f', 2);
	if (bytes >= KiB)
		return QString("%1 KiB").arg((long double)bytes / (long double)KiB, 0, 'f', 1);
	return QString("%1 B").arg((qulonglong)bytes);
}

static int StorageUsagePercent(uint64_t used, uint64_t capacity)
{
	if (!capacity)
		return 0;
	return (int)qMin<uint64_t>(100, (used * 100) / capacity);
}

static QString StorageProfileText(int profile)
{
	switch (profile) {
	case BUFFERED_FILE_STORAGE_HDD:
		return QTStr("Basic.Stats.Storage.Profile.HDD");
	case BUFFERED_FILE_STORAGE_SATA_SSD:
		return QTStr("Basic.Stats.Storage.Profile.SATA");
	case BUFFERED_FILE_STORAGE_NVME:
		return QTStr("Basic.Stats.Storage.Profile.NVMe");
	case BUFFERED_FILE_STORAGE_BALANCED:
	default:
		return QTStr("Basic.Stats.Storage.Profile.Balanced");
	}
}

OBSBasicStats::OBSBasicStats(QWidget *parent, bool closable)
	: QFrame(parent),
	  cpu_info(os_cpu_usage_info_start()),
	  timer(this),
	  recTimeLeft(this)
{
	QVBoxLayout *mainLayout = new QVBoxLayout();
	QGridLayout *topLayout = new QGridLayout();
	outputLayout = new QGridLayout();

	bitrates.reserve(REC_TIME_LEFT_INTERVAL / TIMER_INTERVAL);

	int row = 0;

	auto newStatBare = [&](QString name, QWidget *label, int col) {
		QLabel *typeLabel = new QLabel(name, this);
		topLayout->addWidget(typeLabel, row, col);
		topLayout->addWidget(label, row++, col + 1);
	};

	auto newStat = [&](const char *strLoc, QWidget *label, int col) {
		std::string str = "Basic.Stats.";
		str += strLoc;
		newStatBare(QTStr(str.c_str()), label, col);
	};

	/* --------------------------------------------- */

	cpuUsage = new QLabel(this);
	hddSpace = new QLabel(this);
	recordTimeLeft = new QLabel(this);
	memUsage = new QLabel(this);

	QString str = MakeTimeLeftText(99999, 59);
	int textWidth = recordTimeLeft->fontMetrics().boundingRect(str).width();
	recordTimeLeft->setMinimumWidth(textWidth);

	newStat("CPUUsage", cpuUsage, 0);
	newStat("HDDSpaceAvailable", hddSpace, 0);
	newStat("DiskFullIn", recordTimeLeft, 0);
	newStat("MemoryUsage", memUsage, 0);

	fps = new QLabel(this);
	renderTime = new QLabel(this);
	skippedFrames = new QLabel(this);
	missedFrames = new QLabel(this);
	graphicsThreadTime = new QLabel(this);
	graphicsThreadWakeLateness = new QLabel(this);
	graphicsThreadOverruns = new QLabel(this);
	graphicsThreadStages = new QLabel(this);

	str = MakeMissedFramesText(999999, 999999, 99.99);
	textWidth = missedFrames->fontMetrics().boundingRect(str).width();
	missedFrames->setMinimumWidth(textWidth);

	row = 0;

	newStatBare("FPS", fps, 2);
	newStat("AverageTimeToRender", renderTime, 2);
	newStat("MissedFrames", missedFrames, 2);
	newStat("SkippedFrames", skippedFrames, 2);
	newStat("GraphicsThreadTime", graphicsThreadTime, 2);
	newStat("GraphicsThreadWakeLateness", graphicsThreadWakeLateness, 2);
	newStat("GraphicsThreadOverruns", graphicsThreadOverruns, 2);
	newStat("GraphicsThreadStages", graphicsThreadStages, 2);

	/* --------------------------------------------- */
	QPushButton *closeButton = nullptr;
	if (closable) {
		closeButton = new QPushButton(QTStr("Close"));
	}
	QPushButton *resetButton = new QPushButton(QTStr("Reset"));
	QHBoxLayout *buttonLayout = new QHBoxLayout;
	buttonLayout->addStretch();
	buttonLayout->addWidget(resetButton);
	if (closable) {
		buttonLayout->addWidget(closeButton);
	}

	/* --------------------------------------------- */

	int col = 0;
	auto addOutputCol = [&](const char *loc) {
		QLabel *label = new QLabel(QTStr(loc), this);
		label->setStyleSheet("font-weight: bold");
		outputLayout->addWidget(label, 0, col++);
	};

	addOutputCol("Basic.Settings.Output");
	addOutputCol("Basic.Stats.Status");
	addOutputCol("Basic.Stats.DroppedFrames");
	addOutputCol("Basic.Stats.MegabytesSent");
	addOutputCol("Basic.Stats.Bitrate");

	/* --------------------------------------------- */

	AddOutputLabels(QTStr("Basic.Stats.Output.Stream"));
	AddOutputLabels(QTStr("Basic.Stats.Output.Recording"));

	/* --------------------------------------------- */

	auto *storageGroup = new QGroupBox(QTStr("Basic.Stats.Storage.Title"), this);
	auto *storageLayout = new QGridLayout(storageGroup);
	storageLayout->setColumnStretch(2, 1);
	int storageRow = 0;
	auto addStorageLabel = [&](const char *key, QWidget *value) {
		auto *label = new QLabel(QTStr(key), storageGroup);
		storageLayout->addWidget(label, storageRow, 0);
		storageLayout->addWidget(value, storageRow, 1, 1, 2);
		storageRow++;
	};

	storageStatus = new QLabel(QTStr("Basic.Stats.Storage.Status.Inactive"), storageGroup);
	storageStatus->setWordWrap(true);
	addStorageLabel("Basic.Stats.Storage.Status", storageStatus);
	storageDestination = new QLabel(storageGroup);
	storageDestination->setTextInteractionFlags(Qt::TextSelectableByMouse);
	storageDestination->setWordWrap(true);
	addStorageLabel("Basic.Stats.Storage.Destination", storageDestination);
	storageProfile = new QLabel(storageGroup);
	addStorageLabel("Basic.Stats.Storage.Profile", storageProfile);

	auto *packetQueueRow = new QWidget(storageGroup);
	auto *packetQueueLayout = new QHBoxLayout(packetQueueRow);
	packetQueueLayout->setContentsMargins(0, 0, 0, 0);
	storageWorkerQueueProgress = new QProgressBar(packetQueueRow);
	storageWorkerQueueProgress->setRange(0, 100);
	storageWorkerQueueProgress->setTextVisible(false);
	storageWorkerQueueText = new QLabel(packetQueueRow);
	packetQueueLayout->addWidget(storageWorkerQueueProgress, 1);
	packetQueueLayout->addWidget(storageWorkerQueueText);
	addStorageLabel("Basic.Stats.Storage.WorkerQueue", packetQueueRow);

	storageWorkerInFlightText = new QLabel(storageGroup);
	addStorageLabel("Basic.Stats.Storage.WorkerInFlight", storageWorkerInFlightText);

	storageFragmentPolicyText = new QLabel(storageGroup);
	storageFragmentPolicyText->setWordWrap(true);
	addStorageLabel("Basic.Stats.Storage.FragmentPolicy", storageFragmentPolicyText);

	auto *retainedRow = new QWidget(storageGroup);
	auto *retainedLayout = new QHBoxLayout(retainedRow);
	retainedLayout->setContentsMargins(0, 0, 0, 0);
	storageRetainedProgress = new QProgressBar(retainedRow);
	storageRetainedProgress->setRange(0, 100);
	storageRetainedProgress->setTextVisible(false);
	storageRetainedText = new QLabel(retainedRow);
	retainedLayout->addWidget(storageRetainedProgress, 1);
	retainedLayout->addWidget(storageRetainedText);
	addStorageLabel("Basic.Stats.Storage.RetainedTotal", retainedRow);

	auto *writerPendingRow = new QWidget(storageGroup);
	auto *writerPendingLayout = new QHBoxLayout(writerPendingRow);
	writerPendingLayout->setContentsMargins(0, 0, 0, 0);
	storageWriterPendingProgress = new QProgressBar(writerPendingRow);
	storageWriterPendingProgress->setRange(0, 100);
	storageWriterPendingProgress->setTextVisible(false);
	storageWriterPendingText = new QLabel(writerPendingRow);
	writerPendingLayout->addWidget(storageWriterPendingProgress, 1);
	writerPendingLayout->addWidget(storageWriterPendingText);
	addStorageLabel("Basic.Stats.Storage.WriterPending", writerPendingRow);

	storageWriterAllocation = new QLabel(storageGroup);
	addStorageLabel("Basic.Stats.Storage.WriterAllocation", storageWriterAllocation);
	storageWriterThroughput = new QLabel(storageGroup);
	addStorageLabel("Basic.Stats.Storage.WriterThroughput", storageWriterThroughput);
	storageWriterLatency = new QLabel(storageGroup);
	addStorageLabel("Basic.Stats.Storage.WriterLatency", storageWriterLatency);
	storageProducerWait = new QLabel(storageGroup);
	storageProducerWait->setWordWrap(true);
	addStorageLabel("Basic.Stats.Storage.ProducerWait", storageProducerWait);
	storageAudioPipeline = new QLabel(storageGroup);
	storageAudioPipeline->setWordWrap(true);
	addStorageLabel("Basic.Stats.Storage.AudioPipeline", storageAudioPipeline);
	storageVideoPipeline = new QLabel(storageGroup);
	storageVideoPipeline->setWordWrap(true);
	addStorageLabel("Basic.Stats.Storage.VideoPipeline", storageVideoPipeline);
	storageRawVideoCache = new QLabel(storageGroup);
	storageRawVideoCache->setWordWrap(true);
	addStorageLabel("Basic.Stats.Storage.RawVideoCache", storageRawVideoCache);
	auto *rawVideoCacheProgressRow = new QWidget(storageGroup);
	auto *rawVideoCacheProgressLayout = new QHBoxLayout(rawVideoCacheProgressRow);
	rawVideoCacheProgressLayout->setContentsMargins(0, 0, 0, 0);
	storageRawVideoCacheProgress = new QProgressBar(rawVideoCacheProgressRow);
	storageRawVideoCacheProgress->setRange(0, 100);
	storageRawVideoCacheProgress->setTextVisible(true);
	storageRawVideoCacheProgress->setFormat(QTStr("Basic.Stats.Storage.RawVideoCacheFill"));
	rawVideoCacheProgressLayout->addWidget(storageRawVideoCacheProgress);
	addStorageLabel("Basic.Stats.Storage.RawVideoCacheFillLabel", rawVideoCacheProgressRow);

	videoEncoderGroup = new QGroupBox(QTStr("Basic.Stats.NVENC.Title"), this);
	videoEncoderLayout = new QVBoxLayout(videoEncoderGroup);
	videoEncoderStatus = new QLabel(QTStr("Basic.Stats.NVENC.Empty"), videoEncoderGroup);
	videoEncoderStatus->setWordWrap(true);
	videoEncoderLayout->addWidget(videoEncoderStatus);

	audioGroup = new QGroupBox(QTStr("Basic.Stats.Audio.Title"), this);
	audioLayout = new QVBoxLayout(audioGroup);
	audioStatus = new QLabel(QTStr("Basic.Stats.Audio.Empty"), audioGroup);
	audioStatus->setWordWrap(true);
	audioLayout->addWidget(audioStatus);
	for (int i = 0; i < 12; i++) {
		AudioStatsRow row;
		row.label = new QLabel(audioGroup);
		row.label->setWordWrap(true);
		row.label->hide();
		audioLayout->addWidget(row.label);
		audioStatsRows.push_back(row);
	}

	QVBoxLayout *outputContainerLayout = new QVBoxLayout();
	outputContainerLayout->addWidget(storageGroup);
	outputContainerLayout->addWidget(videoEncoderGroup);
	outputContainerLayout->addWidget(audioGroup);
	outputContainerLayout->addLayout(outputLayout);
	outputContainerLayout->addStretch();

	QWidget *widget = new QWidget(this);
	widget->setLayout(outputContainerLayout);

	QScrollArea *scrollArea = new QScrollArea(this);
	scrollArea->setWidget(widget);
	scrollArea->setWidgetResizable(true);

	/* --------------------------------------------- */

	mainLayout->addLayout(topLayout);
	mainLayout->addWidget(scrollArea);
	mainLayout->addLayout(buttonLayout);
	setLayout(mainLayout);

	/* --------------------------------------------- */
	if (closable) {
		connect(closeButton, &QPushButton::clicked, this, [this]() { close(); });
	}
	connect(resetButton, &QPushButton::clicked, this, [this]() { Reset(); });

	delete shortcutFilter;
	shortcutFilter = CreateShortcutFilter();
	installEventFilter(shortcutFilter);

	resize(800, 280);

	setWindowTitle(QTStr("Basic.Stats"));
#ifndef __APPLE__
	setWindowIcon(QIcon::fromTheme("obs", QIcon(":/res/images/obs.png")));
#endif

	setWindowModality(Qt::NonModal);
	setAttribute(Qt::WA_DeleteOnClose, true);

	QObject::connect(&timer, &QTimer::timeout, this, &OBSBasicStats::Update);
	timer.setInterval(TIMER_INTERVAL);

	if (isVisible()) {
		timer.start();
	}

	Update();

	QObject::connect(&recTimeLeft, &QTimer::timeout, this, &OBSBasicStats::RecordingTimeLeft);
	recTimeLeft.setInterval(REC_TIME_LEFT_INTERVAL);

	OBSBasic *main = OBSBasic::Get();

	const char *geometry = config_get_string(main->Config(), "Stats", "geometry");
	if (geometry != NULL) {
		QByteArray byteArray = QByteArray::fromBase64(QByteArray(geometry));
		restoreGeometry(byteArray);

		QRect windowGeometry = normalGeometry();
		if (!WindowPositionValid(windowGeometry)) {
			QRect rect = QGuiApplication::primaryScreen()->geometry();
			setGeometry(QStyle::alignedRect(Qt::LeftToRight, Qt::AlignCenter, size(), rect));
		}
	}

	obs_frontend_add_event_callback(OBSFrontendEvent, this);

	if (obs_frontend_recording_active()) {
		StartRecTimeLeft();
	}
}

void OBSBasicStats::closeEvent(QCloseEvent *event)
{
	OBSBasic *main = OBSBasic::Get();
	if (isVisible()) {
		config_set_string(main->Config(), "Stats", "geometry", saveGeometry().toBase64().constData());
		config_save_safe(main->Config(), "tmp", nullptr);
	}

	// This code is only reached when the non-dockable stats window is
	// manually closed or OBS is exiting.
	obs_frontend_remove_event_callback(OBSFrontendEvent, this);

	QWidget::closeEvent(event);
}

OBSBasicStats::~OBSBasicStats()
{
	delete shortcutFilter;
	os_cpu_usage_info_destroy(cpu_info);
}

void OBSBasicStats::AddOutputLabels(QString name)
{
	OutputLabels ol;
	ol.name = new QLabel(name, this);
	ol.status = new QLabel(this);
	ol.droppedFrames = new QLabel(this);
	ol.megabytesSent = new QLabel(this);
	ol.bitrate = new QLabel(this);

	int col = 0;
	int row = outputLabels.size() + 1;
	outputLayout->addWidget(ol.name, row, col++);
	outputLayout->addWidget(ol.status, row, col++);
	outputLayout->addWidget(ol.droppedFrames, row, col++);
	outputLayout->addWidget(ol.megabytesSent, row, col++);
	outputLayout->addWidget(ol.bitrate, row, col++);
	outputLabels.push_back(ol);
}

static uint32_t first_encoded = 0xFFFFFFFF;
static uint32_t first_skipped = 0xFFFFFFFF;
static uint32_t first_rendered = 0xFFFFFFFF;
static uint32_t first_lagged = 0xFFFFFFFF;

void OBSBasicStats::InitializeValues()
{
	video_t *video = obs_get_video();
	first_encoded = video_output_get_total_frames(video);
	first_skipped = video_output_get_skipped_frames(video);
	first_rendered = obs_get_total_frames();
	first_lagged = obs_get_lagged_frames();
	obs_get_video_performance_stats(&firstPerformanceStats);
}

void OBSBasicStats::Update()
{
	OBSBasic *main = OBSBasic::Get();

	/* TODO: Un-hardcode */

	struct obs_video_info ovi = {};
	obs_get_video_info(&ovi);

	OBSOutputAutoRelease strOutput = obs_frontend_get_streaming_output();
	OBSOutputAutoRelease recOutput = obs_frontend_get_recording_output();

	UpdateStorageStats(recOutput);
	UpdateRawVideoCache();
	UpdateNVENCStats(strOutput, recOutput);
	UpdateAudioStats(strOutput, recOutput);

	if (!strOutput && !recOutput) {
		return;
	}

	/* ------------------------------------------- */
	/* general usage                               */

	double curFPS = obs_get_active_fps();
	double obsFPS = (double)ovi.fps_num / (double)ovi.fps_den;

	QString str = QString::number(curFPS, 'f', 2);
	fps->setText(str);

	if (curFPS < (obsFPS * 0.8)) {
		setClasses(fps, "text-danger");
	} else if (curFPS < (obsFPS * 0.95)) {
		setClasses(fps, "text-warning");
	} else {
		setClasses(fps, "");
	}

	/* ------------------ */

	double usage = os_cpu_usage_info_query(cpu_info);
	str = QString::number(usage, 'g', 2) + QStringLiteral("%");
	cpuUsage->setText(str);

	/* ------------------ */

	const char *path = main->GetCurrentOutputPath();

#define MBYTE (1024ULL * 1024ULL)
#define GBYTE (1024ULL * 1024ULL * 1024ULL)
#define TBYTE (1024ULL * 1024ULL * 1024ULL * 1024ULL)
	num_bytes = os_get_free_disk_space(path);
	QString abrv = QStringLiteral(" MB");
	long double num;

	num = (long double)num_bytes / (1024.0l * 1024.0l);
	if (num_bytes > TBYTE) {
		num /= 1024.0l * 1024.0l;
		abrv = QStringLiteral(" TB");
	} else if (num_bytes > GBYTE) {
		num /= 1024.0l;
		abrv = QStringLiteral(" GB");
	}

	str = QString::number(num, 'f', 1) + abrv;
	hddSpace->setText(str);

	if (num_bytes < GBYTE) {
		setClasses(hddSpace, "text-danger");
	} else if (num_bytes < (5 * GBYTE)) {
		setClasses(hddSpace, "text-warning");
	} else {
		setClasses(hddSpace, "");
	}

	/* ------------------ */

	num = (long double)os_get_proc_resident_size() / (1024.0l * 1024.0l);

	str = QString::number(num, 'f', 1) + QStringLiteral(" MB");
	memUsage->setText(str);

	/* ------------------ */

	num = (long double)obs_get_average_frame_time_ns() / 1000000.0l;

	str = QString::number(num, 'f', 1) + QStringLiteral(" ms");
	renderTime->setText(str);

	long double fpsFrameTime = (long double)ovi.fps_den * 1000.0l / (long double)ovi.fps_num;

	if (num > fpsFrameTime) {
		setClasses(renderTime, "text-danger");
	} else if (num > fpsFrameTime * 0.75l) {
		setClasses(renderTime, "text-warning");
	} else {
		setClasses(renderTime, "");
	}

	/* ------------------ */

	struct obs_video_performance_stats performance = {};
	obs_get_video_performance_stats(&performance);
	if (performance.frame_samples < firstPerformanceStats.frame_samples ||
	    performance.frame_cpu_samples < firstPerformanceStats.frame_cpu_samples ||
	    performance.frame_deadline_misses < firstPerformanceStats.frame_deadline_misses) {
		firstPerformanceStats = performance;
	}
	const uint64_t frameSamples = performance.frame_samples - firstPerformanceStats.frame_samples;
	const uint64_t cpuSamples = performance.frame_cpu_samples - firstPerformanceStats.frame_cpu_samples;
	const uint64_t wallNs = performance.frame_wall_ns_total - firstPerformanceStats.frame_wall_ns_total;
	const uint64_t cpuNs = performance.frame_cpu_ns_total - firstPerformanceStats.frame_cpu_ns_total;
	const double avgWallMs = frameSamples ? (double)wallNs / (double)frameSamples / 1000000.0 : 0.0;
	const double avgCpuMs = cpuSamples ? (double)cpuNs / (double)cpuSamples / 1000000.0 : 0.0;
	const double avgNonCpuMs = avgWallMs > avgCpuMs ? avgWallMs - avgCpuMs : 0.0;
	if (cpuSamples) {
		graphicsThreadTime->setText(QString("%1 / %2 / %3 ms")
						    .arg(avgWallMs, 0, 'f', 2)
						    .arg(avgCpuMs, 0, 'f', 2)
						    .arg(avgNonCpuMs, 0, 'f', 2));
	} else {
		graphicsThreadTime->setText(QString("%1 ms / CPU unavailable").arg(avgWallMs, 0, 'f', 2));
	}
	const uint64_t wakeLateFrames = performance.frame_wake_late_frames -
				       firstPerformanceStats.frame_wake_late_frames;
	const uint64_t wakeLatenessNs = performance.frame_wake_lateness_ns_total -
					firstPerformanceStats.frame_wake_lateness_ns_total;
	const double avgWakeLatenessMs =
		wakeLateFrames ? (double)wakeLatenessNs / (double)wakeLateFrames / 1000000.0 : 0.0;
	graphicsThreadWakeLateness->setText(QString("%1 / %2 / %3 ms")
						    .arg(wakeLateFrames)
						    .arg(avgWakeLatenessMs, 0, 'f', 2)
						    .arg((double)performance.frame_wake_lateness_ns_max / 1000000.0, 0, 'f', 2));
	const uint64_t cpuDominated = performance.frame_cpu_dominated_misses -
				      firstPerformanceStats.frame_cpu_dominated_misses;
	const uint64_t wallOnly = performance.frame_wall_only_misses -
				  firstPerformanceStats.frame_wall_only_misses;
	const uint64_t mixed = performance.frame_mixed_misses -
			       firstPerformanceStats.frame_mixed_misses;
	const uint64_t unknown = performance.frame_unknown_attribution_misses -
				 firstPerformanceStats.frame_unknown_attribution_misses;
	const uint64_t deadlineMisses = performance.frame_deadline_misses -
					firstPerformanceStats.frame_deadline_misses;
	const uint64_t preworkMisses = performance.frame_deadlines_missed_before_work -
					firstPerformanceStats.frame_deadlines_missed_before_work;
	graphicsThreadOverruns->setText(QString("%1 / pre-work %2 (%3 / %4 / %5 / %6)")
						.arg(deadlineMisses)
						.arg(preworkMisses)
						.arg(cpuDominated)
						.arg(wallOnly)
						.arg(mixed)
						.arg(unknown));
	const uint64_t avgTickUs =
		frameSamples ? (performance.tick_ns_total - firstPerformanceStats.tick_ns_total) / frameSamples / 1000ULL : 0;
	const uint64_t avgOutputUs =
		frameSamples ? (performance.output_frame_ns_total - firstPerformanceStats.output_frame_ns_total) /
				       frameSamples / 1000ULL : 0;
	const uint64_t avgRenderUs =
		frameSamples ? (performance.render_displays_ns_total - firstPerformanceStats.render_displays_ns_total) /
				       frameSamples / 1000ULL : 0;
	const uint64_t avgTasksUs =
		frameSamples ? (performance.graphics_tasks_ns_total - firstPerformanceStats.graphics_tasks_ns_total) /
				       frameSamples / 1000ULL : 0;
	graphicsThreadStages->setText(QString("%1 / %2 / %3 / %4 ms")
					      .arg(avgTickUs / 1000.0, 0, 'f', 2)
					      .arg(avgOutputUs / 1000.0, 0, 'f', 2)
					      .arg(avgRenderUs / 1000.0, 0, 'f', 2)
					      .arg(avgTasksUs / 1000.0, 0, 'f', 2));

	/* ------------------ */

	video_t *video = obs_get_video();
	uint32_t total_encoded = video_output_get_total_frames(video);
	uint32_t total_skipped = video_output_get_skipped_frames(video);

	if (total_encoded < first_encoded || total_skipped < first_skipped) {
		first_encoded = total_encoded;
		first_skipped = total_skipped;
	}
	total_encoded -= first_encoded;
	total_skipped -= first_skipped;

	num = total_encoded ? (long double)total_skipped / (long double)total_encoded : 0.0l;
	num *= 100.0l;

	str = QString("%1 / %2 (%3%)")
		      .arg(QString::number(total_skipped), QString::number(total_encoded),
			   QString::number(num, 'f', 1));
	skippedFrames->setText(str);

	if (num > 5.0l) {
		setClasses(skippedFrames, "text-danger");
	} else if (num > 1.0l) {
		setClasses(skippedFrames, "text-warning");
	} else {
		setClasses(skippedFrames, "");
	}

	/* ------------------ */

	uint32_t total_rendered = obs_get_total_frames();
	uint32_t total_lagged = obs_get_lagged_frames();

	if (total_rendered < first_rendered || total_lagged < first_lagged) {
		first_rendered = total_rendered;
		first_lagged = total_lagged;
	}
	total_rendered -= first_rendered;
	total_lagged -= first_lagged;

	num = total_rendered ? (long double)total_lagged / (long double)total_rendered : 0.0l;
	num *= 100.0l;

	str = MakeMissedFramesText(total_lagged, total_rendered, num);
	missedFrames->setText(str);

	if (num > 5.0l) {
		setClasses(missedFrames, "text-danger");
	} else if (num > 1.0l) {
		setClasses(missedFrames, "text-warning");
	} else {
		setClasses(missedFrames, "");
	}

	/* ------------------------------------------- */
	/* recording/streaming stats                   */

	outputLabels[0].Update(strOutput, false);
	outputLabels[1].Update(recOutput, true);

	if (obs_output_active(recOutput)) {
		long double kbps = outputLabels[1].kbps;
		bitrates.push_back(kbps);
	}
}


void OBSBasicStats::UpdateStorageStats(obs_output_t *output)
{
	auto setUnavailable = [this](const QString &message) {
		storageStatus->setText(message);
		storageDestination->setText(QString());
		storageProfile->setText(QStringLiteral("—"));
		storageWorkerQueueProgress->setValue(0);
		storageWorkerQueueText->setText(QStringLiteral("—"));
		storageWorkerInFlightText->setText(QStringLiteral("—"));
		storageFragmentPolicyText->setText(QStringLiteral("—"));
		storageRetainedProgress->setValue(0);
		storageRetainedText->setText(QStringLiteral("—"));
		storageWriterPendingProgress->setValue(0);
		storageWriterPendingText->setText(QStringLiteral("—"));
		storageWriterAllocation->setText(QStringLiteral("—"));
		storageWriterThroughput->setText(QStringLiteral("—"));
		storageWriterLatency->setText(QStringLiteral("—"));
		storageProducerWait->setText(QStringLiteral("—"));
		storageAudioPipeline->setText(QStringLiteral("—"));
		storageVideoPipeline->setText(QStringLiteral("—"));
		setClasses(storageStatus, "");
		storageSampleValid = false;
		storageOutputName.clear();
		storageObservedPeakWriterBytes = 0;
	};

	if (!output || !obs_output_active(output)) {
		setUnavailable(QTStr("Basic.Stats.Storage.Status.Inactive"));
		return;
	}

	calldata_t cd;
	calldata_init(&cd);
	proc_handler_t *handler = obs_output_get_proc_handler(output);
	if (!proc_handler_call(handler, "get_storage_stats", &cd)) {
		calldata_free(&cd);
		setUnavailable(QTStr("Basic.Stats.Storage.Status.Unsupported"));
		return;
	}

	const bool snapshotValid = calldata_bool(&cd, "snapshot_valid");
	if (!snapshotValid) {
		calldata_free(&cd);
		return;
	}

	const bool active = calldata_bool(&cd, "active");
	const int profile = (int)calldata_int(&cd, "profile");
	const uint64_t queueBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "worker_queue_bytes"));
	const uint64_t queueLimit = (uint64_t)qMax(0LL, calldata_int(&cd, "worker_queue_limit_bytes"));
	const uint64_t queuePackets = (uint64_t)qMax(0LL, calldata_int(&cd, "worker_queue_packets"));
	const uint64_t queueLimitPackets = (uint64_t)qMax(0LL, calldata_int(&cd, "worker_queue_limit_packets"));
	const uint64_t queuePeakBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "worker_queue_peak_bytes"));
	const uint64_t queuePeakPackets = (uint64_t)qMax(0LL, calldata_int(&cd, "worker_queue_peak_packets"));
	const uint64_t inFlightBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "worker_in_flight_bytes"));
	const uint64_t inFlightPackets = (uint64_t)qMax(0LL, calldata_int(&cd, "worker_in_flight_packets"));
	const uint64_t movFragmentMaxBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "mov_fragment_max_bytes"));
	const uint64_t movFragmentDurationUs = (uint64_t)qMax(0LL, calldata_int(&cd, "mov_fragment_duration_us"));
	const uint64_t retainedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "retained_total_bytes"));
	const uint64_t retainedLimit = (uint64_t)qMax(0LL, calldata_int(&cd, "retained_total_limit_bytes"));
	const uint64_t retainedPeakBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "retained_total_peak_bytes"));
	const bool queueAccepting = calldata_bool(&cd, "worker_queue_accepting");
	const bool queueLimitReached = calldata_bool(&cd, "worker_queue_limit_reached");
	const bool retainedLimitReached = calldata_bool(&cd, "retained_limit_reached");
	const bool writerAvailable = calldata_bool(&cd, "writer_available");
	const uint64_t writerCapacity = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_buffer_capacity_bytes"));
	const uint64_t writerAllocated = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_allocated_bytes"));
	const uint64_t writerQueued = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_queued_bytes"));
	const uint64_t writerInFlight = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_in_flight_bytes"));
	const uint64_t writerPeak = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_peak_pending_bytes"));
	const uint64_t bytesWritten = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_bytes_written"));
	const uint64_t writeTimeNs = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_time_ns"));
	const uint64_t writeCount = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_count"));
	const uint64_t maxWriteTimeNs = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_max_time_ns"));
	const uint64_t flushTimeNs = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_flush_time_ns"));
	const uint64_t flushCount = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_flush_count"));
	const uint64_t maxFlushTimeNs = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_max_flush_time_ns"));
	const uint64_t producerWaitNs = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_producer_wait_ns"));
	const uint64_t producerWaitCount = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_producer_wait_count"));
	const uint64_t maxProducerWaitNs = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_max_producer_wait_ns"));
	const uint64_t currentProducerWaitNs = (uint64_t)qMax(0LL, calldata_int(&cd, "writer_current_producer_wait_ns"));
	const bool producerWaiting = calldata_bool(&cd, "writer_producer_waiting");
	const bool writerError = calldata_bool(&cd, "writer_error");
	const uint64_t audioQueuePackets = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_queue_packets"));
	const uint64_t audioQueueBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_queue_bytes"));
	const uint64_t audioInFlightPackets = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_in_flight_packets"));
	const uint64_t audioInFlightBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_in_flight_bytes"));
	const uint64_t audioQueued = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_packets_queued"));
	const uint64_t audioQueuedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_bytes_queued"));
	const uint64_t audioMuxed = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_packets_submitted_to_muxer"));
	const uint64_t audioMuxedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_bytes_submitted_to_muxer"));
	const uint64_t audioDiscarded = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_packets_discarded"));
	const uint64_t audioDiscardedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_bytes_discarded"));
	const uint64_t audioRejected = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_packets_rejected"));
	const uint64_t audioRejectedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "audio_bytes_rejected"));
	const uint64_t videoQueuePackets = (uint64_t)qMax(0LL, calldata_int(&cd, "video_queue_packets"));
	const uint64_t videoQueueBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "video_queue_bytes"));
	const uint64_t videoInFlightPackets = (uint64_t)qMax(0LL, calldata_int(&cd, "video_in_flight_packets"));
	const uint64_t videoInFlightBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "video_in_flight_bytes"));
	const uint64_t videoQueued = (uint64_t)qMax(0LL, calldata_int(&cd, "video_packets_queued"));
	const uint64_t videoQueuedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "video_bytes_queued"));
	const uint64_t videoMuxed = (uint64_t)qMax(0LL, calldata_int(&cd, "video_packets_submitted_to_muxer"));
	const uint64_t videoMuxedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "video_bytes_submitted_to_muxer"));
	const uint64_t videoDiscarded = (uint64_t)qMax(0LL, calldata_int(&cd, "video_packets_discarded"));
	const uint64_t videoDiscardedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "video_bytes_discarded"));
	const uint64_t videoRejected = (uint64_t)qMax(0LL, calldata_int(&cd, "video_packets_rejected"));
	const uint64_t videoRejectedBytes = (uint64_t)qMax(0LL, calldata_int(&cd, "video_bytes_rejected"));
	calldata_free(&cd);

	if (!active) {
		setUnavailable(QTStr("Basic.Stats.Storage.Status.Inactive"));
		return;
	}

	OBSBasic *main = OBSBasic::Get();
	const char *path = main ? main->GetCurrentOutputPath() : nullptr;
	const QString destination = path && *path ? QString::fromUtf8(path)
						       : QTStr("Basic.Stats.Storage.UnknownDestination");
	storageDestination->setText(destination);
	storageDestination->setToolTip(destination);
	storageProfile->setText(StorageProfileText(profile));
	storageAudioPipeline->setText(
		QTStr("Basic.Stats.Storage.AudioPipelineValue")
			.arg((qulonglong)audioQueued)
			.arg((qulonglong)audioQueuedBytes)
			.arg((qulonglong)audioMuxed)
			.arg((qulonglong)audioMuxedBytes)
			.arg((qulonglong)(audioQueuePackets + audioInFlightPackets))
			.arg((qulonglong)(audioQueueBytes + audioInFlightBytes))
			.arg((qulonglong)audioDiscarded)
			.arg((qulonglong)audioDiscardedBytes)
			.arg((qulonglong)audioRejected)
			.arg((qulonglong)audioRejectedBytes));
	storageVideoPipeline->setText(
		QTStr("Basic.Stats.Storage.VideoPipelineValue")
			.arg((qulonglong)videoQueued).arg((qulonglong)videoQueuedBytes)
			.arg((qulonglong)videoMuxed).arg((qulonglong)videoMuxedBytes)
			.arg((qulonglong)(videoQueuePackets + videoInFlightPackets))
			.arg((qulonglong)(videoQueueBytes + videoInFlightBytes))
			.arg((qulonglong)videoDiscarded).arg((qulonglong)videoDiscardedBytes)
			.arg((qulonglong)videoRejected).arg((qulonglong)videoRejectedBytes));

	const uint64_t writerPending = writerQueued + writerInFlight;
	storageWorkerQueueProgress->setValue(StorageUsagePercent(queueBytes, queueLimit));
	storageRetainedProgress->setValue(StorageUsagePercent(retainedBytes, retainedLimit));
	storageWriterPendingProgress->setValue(StorageUsagePercent(writerPending, writerCapacity));
	storageWorkerQueueText->setText(
		QTStr("Basic.Stats.Storage.QueueValue")
			.arg(FormatStorageBytes(queueBytes), FormatStorageBytes(queueLimit))
			.arg((qulonglong)queuePackets)
			.arg((qulonglong)queueLimitPackets)
			.arg(FormatStorageBytes(queuePeakBytes))
			.arg((qulonglong)queuePeakPackets));
	storageWorkerInFlightText->setText(
		QTStr("Basic.Stats.Storage.InFlightValue")
			.arg(FormatStorageBytes(inFlightBytes))
			.arg((qulonglong)inFlightPackets));
	storageFragmentPolicyText->setText(
		QTStr("Basic.Stats.Storage.FragmentPolicyValue")
			.arg(FormatStorageBytes(movFragmentMaxBytes))
			.arg((qulonglong)(movFragmentDurationUs / 1000000ULL)));
	storageRetainedText->setText(
		QTStr("Basic.Stats.Storage.RetainedValue")
			.arg(FormatStorageBytes(retainedBytes), FormatStorageBytes(retainedLimit))
			.arg(FormatStorageBytes(retainedPeakBytes)));
	storageWriterAllocation->setText(
		QTStr("Basic.Stats.Storage.AllocationValue")
			.arg(FormatStorageBytes(writerAllocated), FormatStorageBytes(writerCapacity)));

	if (!writerAvailable) {
		storageWriterPendingText->setText(QTStr("Basic.Stats.Storage.WriterTransition"));
		storageWriterThroughput->setText(QTStr("Basic.Stats.Storage.WriterTransition"));
		storageWriterLatency->setText(QTStr("Basic.Stats.Storage.WriterTransition"));
		storageProducerWait->setText(QTStr("Basic.Stats.Storage.WriterTransition"));
		storageStatus->setText(QTStr("Basic.Stats.Storage.Status.Transition"));
		setClasses(storageStatus, "text-warning");
		return;
	}

	const uint64_t nowNs = os_gettime_ns();
	const QString outputName = QString::fromUtf8(obs_output_get_name(output));
	const bool resetSample = !storageSampleValid || storageOutputName != outputName ||
		bytesWritten < storageLastBytesWritten || writeTimeNs < storageLastWriteTimeNs ||
		writeCount < storageLastWriteCount || producerWaitNs < storageLastProducerWaitNs ||
		producerWaitCount < storageLastProducerWaitCount || nowNs <= storageLastSampleNs;

	uint64_t bytesDelta = 0;
	uint64_t writeTimeDelta = 0;
	uint64_t writeCountDelta = 0;
	uint64_t waitTimeDelta = 0;
	uint64_t waitCountDelta = 0;
	long double sampleSeconds = 0.0l;

	if (resetSample) {
		storageObservedPeakWriterBytes = qMax(writerPeak, writerPending);
	} else {
		bytesDelta = bytesWritten - storageLastBytesWritten;
		writeTimeDelta = writeTimeNs - storageLastWriteTimeNs;
		writeCountDelta = writeCount - storageLastWriteCount;
		waitTimeDelta = producerWaitNs - storageLastProducerWaitNs;
		waitCountDelta = producerWaitCount - storageLastProducerWaitCount;
		sampleSeconds = (long double)(nowNs - storageLastSampleNs) / 1000000000.0l;
		storageObservedPeakWriterBytes = qMax(storageObservedPeakWriterBytes, qMax(writerPeak, writerPending));
	}

	storageSampleValid = true;
	storageOutputName = outputName;
	storageLastSampleNs = nowNs;
	storageLastBytesWritten = bytesWritten;
	storageLastWriteTimeNs = writeTimeNs;
	storageLastWriteCount = writeCount;
	storageLastProducerWaitNs = producerWaitNs;
	storageLastProducerWaitCount = producerWaitCount;

	storageWriterPendingText->setText(
		QTStr("Basic.Stats.Storage.WriterValue")
			.arg(FormatStorageBytes(writerPending), FormatStorageBytes(writerCapacity))
			.arg(FormatStorageBytes(storageObservedPeakWriterBytes)));

	const long double throughput =
		sampleSeconds > 0.0l ? (long double)bytesDelta / (1024.0l * 1024.0l) / sampleSeconds : 0.0l;
	storageWriterThroughput->setText(
		QTStr("Basic.Stats.Storage.ThroughputValue").arg((double)throughput, 0, 'f', 2));

	const long double averageWriteMs =
		writeCountDelta ? (long double)writeTimeDelta / (long double)writeCountDelta / 1000000.0l : 0.0l;
	const long double peakWriteMs = (long double)maxWriteTimeNs / 1000000.0l;
	const long double averageFlushMs =
		flushCount ? (long double)flushTimeNs / (long double)flushCount / 1000000.0l : 0.0l;
	const long double peakFlushMs = (long double)maxFlushTimeNs / 1000000.0l;
	storageWriterLatency->setText(
		QTStr("Basic.Stats.Storage.LatencyValue")
			.arg((double)averageWriteMs, 0, 'f', 3)
			.arg((double)peakWriteMs, 0, 'f', 3)
			.arg((double)averageFlushMs, 0, 'f', 3)
			.arg((double)peakFlushMs, 0, 'f', 3)
			.arg((qulonglong)flushCount));

	const long double waitMs = (long double)waitTimeDelta / 1000000.0l;
	const long double currentWaitMs = (long double)currentProducerWaitNs / 1000000.0l;
	const long double peakWaitMs = (long double)maxProducerWaitNs / 1000000.0l;
	storageProducerWait->setText(
		QTStr("Basic.Stats.Storage.ProducerWaitValue")
			.arg((double)waitMs, 0, 'f', 2)
			.arg((qulonglong)waitCountDelta)
			.arg((double)currentWaitMs, 0, 'f', 2)
			.arg((double)peakWaitMs, 0, 'f', 2));

	QString status;
	QString statusClass;
	if (writerError) {
		status = QTStr("Basic.Stats.Storage.Status.WriterError");
		statusClass = "text-danger";
	} else if (retainedLimitReached) {
		status = QTStr("Basic.Stats.Storage.Status.RetainedLimit");
		statusClass = "text-danger";
	} else if (queueLimitReached) {
		status = QTStr("Basic.Stats.Storage.Status.WorkerQueueLimit");
		statusClass = "text-danger";
	} else if (!queueAccepting) {
		status = QTStr("Basic.Stats.Storage.Status.QueueClosed");
		statusClass = "text-danger";
	} else if (producerWaiting || waitTimeDelta >= 10'000'000ULL) {
		status = QTStr("Basic.Stats.Storage.Status.WriterBackpressure");
		statusClass = "text-warning";
	} else if ((queueLimit && queueBytes >= queueLimit / 2) ||
		   (retainedLimit && retainedBytes >= retainedLimit * 3 / 4) ||
		   (writerCapacity && writerPending >= writerCapacity * 3 / 4)) {
		status = QTStr("Basic.Stats.Storage.Status.QueuePressure");
		statusClass = "text-warning";
	} else {
		status = QTStr("Basic.Stats.Storage.Status.NoPressure");
		statusClass.clear();
	}
	storageStatus->setText(status);
	setClasses(storageStatus, statusClass);
}

void OBSBasicStats::StartRecTimeLeft()
{
	if (recTimeLeft.isActive()) {
		ResetRecTimeLeft();
	}

	recordTimeLeft->setText(QTStr("Calculating"));
	recTimeLeft.start();
}

void OBSBasicStats::ResetRecTimeLeft()
{
	if (recTimeLeft.isActive()) {
		bitrates.clear();
		recTimeLeft.stop();
		recordTimeLeft->setText(QTStr(""));
	}
}

void OBSBasicStats::RecordingTimeLeft()
{
	if (bitrates.empty()) {
		return;
	}

	long double averageBitrate = accumulate(bitrates.begin(), bitrates.end(), 0.0) / (long double)bitrates.size();
	if (averageBitrate == 0) {
		return;
	}

	long double bytesPerSec = (averageBitrate / 8.0l) * 1000.0l;
	long double secondsUntilFull = (long double)num_bytes / bytesPerSec;

	bitrates.clear();

	int totalMinutes = (int)secondsUntilFull / 60;
	int minutes = totalMinutes % 60;
	int hours = totalMinutes / 60;

	QString text = MakeTimeLeftText(hours, minutes);
	recordTimeLeft->setText(text);
	recordTimeLeft->setMinimumWidth(recordTimeLeft->width());
}

void OBSBasicStats::Reset()
{
	timer.start();

	first_encoded = 0xFFFFFFFF;
	first_skipped = 0xFFFFFFFF;
	first_rendered = 0xFFFFFFFF;
	first_lagged = 0xFFFFFFFF;

	OBSOutputAutoRelease strOutput = obs_frontend_get_streaming_output();
	OBSOutputAutoRelease recOutput = obs_frontend_get_recording_output();

	outputLabels[0].Reset(strOutput);
	outputLabels[1].Reset(recOutput);
	ResetAudioStats(strOutput, recOutput);
	storageSampleValid = false;
	storageObservedPeakWriterBytes = 0;
	Update();
}

void OBSBasicStats::ResetAudioStats(obs_output_t *stream, obs_output_t *record)
{
	QList<obs_encoder_t *> encoders;
	auto collect = [&encoders](obs_output_t *output) {
		if (!output)
			return;
		for (size_t i = 0; i < MAX_OUTPUT_AUDIO_ENCODERS; i++) {
			obs_encoder_t *encoder = obs_output_get_audio_encoder(output, i);
			if (encoder && !encoders.contains(encoder))
				encoders.push_back(encoder);
		}
	};
	collect(stream);
	collect(record);
	for (obs_encoder_t *encoder : encoders)
		obs_encoder_reset_audio_stats(encoder);
	for (auto &row : audioStatsRows) {
		row.encoderIdentity = 0;
		row.lastInputSamples = 0;
		row.lastPackets = 0;
		row.lastBytes = 0;
		row.lastSampleNs = 0;
	}
}

void OBSBasicStats::UpdateRawVideoCache()
{
	video_t *video = obs_get_video();
	if (!video) {
		storageRawVideoCache->setText(QTStr("Basic.Stats.Storage.RawVideoCacheInactive"));
		storageRawVideoCacheProgress->setValue(0);
		return;
	}

	struct video_output_cache_stats stats = {};
	/* The cache snapshot uses try-locks; retain the previous display on
	 * contention rather than making the Qt Stats timer wait on video I/O. */
	if (!video_output_get_cache_stats(video, &stats))
		return;

	const QString sequence = QTStr("Basic.Stats.Storage.RawVideoCacheSequence")
		.arg((qulonglong)stats.accepted_sequence)
		.arg((qulonglong)stats.processed_sequence)
		.arg((qulonglong)stats.sequence_backlog);
	const QString pressure = stats.overflow_pending
		? QTStr("Basic.Stats.Storage.RawVideoCacheOverflow")
		: QTStr("Basic.Stats.Storage.RawVideoCacheNormal");
	storageRawVideoCache->setText(
		QTStr("Basic.Stats.Storage.RawVideoCacheValue")
			.arg(stats.active ? QTStr("Basic.Stats.Storage.RawVideoCacheActive")
					 : QTStr("Basic.Stats.Storage.RawVideoCacheInactive"))
			.arg((qulonglong)stats.in_use).arg((qulonglong)stats.capacity)
			.arg((qulonglong)stats.available)
			.arg((qulonglong)stats.overflowed_frames)
			.arg(sequence).arg(pressure));
	storageRawVideoCacheProgress->setValue(
		stats.capacity ? (int)((uint64_t)stats.in_use * 100 / stats.capacity) : 0);
	storageRawVideoCacheProgress->setFormat(QTStr("Basic.Stats.Storage.RawVideoCacheFill"));
}

void OBSBasicStats::UpdateNVENCStats(obs_output_t *stream, obs_output_t *record)
{
	struct VideoEncoderEntry {
		obs_encoder_t *encoder;
		QString outputNames;
	};
	QList<VideoEncoderEntry> entries;
	auto collect = [&entries](obs_output_t *output, const QString &outputName) {
		if (!output || !obs_output_active(output))
			return;
		for (size_t i = 0; i < MAX_OUTPUT_VIDEO_ENCODERS; i++) {
			obs_encoder_t *encoder = obs_output_get_video_encoder2(output, i);
			if (!encoder)
				continue;

			int found = -1;
			for (int j = 0; j < entries.size(); j++) {
				if (entries[j].encoder == encoder) {
					found = j;
					break;
				}
			}
			if (found < 0)
				entries.push_back({encoder, outputName});
			else if (!entries[found].outputNames.contains(outputName))
				entries[found].outputNames += QStringLiteral(" + ") + outputName;
		}
	};
	collect(stream, QTStr("Basic.Stats.Output.Stream"));
	collect(record, QTStr("Basic.Stats.Output.Recording"));

	int supportedCount = 0;
	for (const VideoEncoderEntry &entry : entries) {
		struct obs_encoder_video_pipeline_stats stats = {};
		if (!obs_encoder_get_video_pipeline_stats(entry.encoder, &stats))
			continue;

		if (supportedCount >= nvencStatsRows.size()) {
			NVENCStatsRow row;
			row.container = new QWidget(videoEncoderGroup);
			auto *layout = new QVBoxLayout(row.container.data());
			layout->setContentsMargins(0, 4, 0, 4);
			row.label = new QLabel(row.container.data());
			row.label->setWordWrap(true);
			row.label->setTextInteractionFlags(Qt::TextSelectableByMouse);
			row.inputProgress = new QProgressBar(row.container.data());
			row.deferredProgress = new QProgressBar(row.container.data());
			row.submissionProgress = new QProgressBar(row.container.data());
			row.inFlightProgress = new QProgressBar(row.container.data());
			row.sharedGpuProgress = new QProgressBar(row.container.data());
			row.sharedGpuMemoryProgress = new QProgressBar(row.container.data());
			row.laneProgress = new QProgressBar(row.container.data());

			row.inputProgress->setRange(0, 100);
			row.inputProgress->setTextVisible(true);
			row.inputProgress->setFormat(QTStr("Basic.Stats.NVENC.InputPool"));
			row.deferredProgress->setRange(0, 100);
			row.deferredProgress->setTextVisible(true);
			row.deferredProgress->setFormat(QTStr("Basic.Stats.NVENC.DeferredPool"));
			row.submissionProgress->setRange(0, 100);
			row.submissionProgress->setTextVisible(true);
			row.submissionProgress->setFormat(QTStr("Basic.Stats.NVENC.SubmissionQueue"));
			row.inFlightProgress->setRange(0, 100);
			row.inFlightProgress->setTextVisible(true);
			row.inFlightProgress->setFormat(QTStr("Basic.Stats.NVENC.InFlight"));
			row.sharedGpuProgress->setRange(0, 100);
			row.sharedGpuProgress->setTextVisible(true);
			row.sharedGpuProgress->setFormat(QTStr("Basic.Stats.NVENC.SharedGPUProgress"));
			row.sharedGpuMemoryProgress->setRange(0, 100);
			row.sharedGpuMemoryProgress->setTextVisible(true);
			row.sharedGpuMemoryProgress->setFormat(QTStr("Basic.Stats.NVENC.SharedGPUMemoryProgress"));
			row.laneProgress->setRange(0, 100);
			row.laneProgress->setTextVisible(true);
			row.laneProgress->setFormat(QTStr("Basic.Stats.NVENC.LaneProgress"));

			layout->addWidget(row.label.data());
			layout->addWidget(row.inputProgress.data());
			layout->addWidget(row.deferredProgress.data());
			layout->addWidget(row.submissionProgress.data());
			layout->addWidget(row.inFlightProgress.data());
			layout->addWidget(row.sharedGpuProgress.data());
			layout->addWidget(row.sharedGpuMemoryProgress.data());
			layout->addWidget(row.laneProgress.data());
			videoEncoderLayout->addWidget(row.container.data());
			nvencStatsRows.push_back(row);
		}

		NVENCStatsRow &row = nvencStatsRows[supportedCount++];
		const QString heading = QTStr("Basic.Stats.NVENC.Encoder")
			.arg(entry.outputNames)
			.arg(QString::fromUtf8(obs_encoder_get_name(entry.encoder)))
			.arg(QString::fromUtf8(obs_encoder_get_codec(entry.encoder)));
		const QString mode = QTStr("Basic.Stats.NVENC.Mode")
			.arg(stats.worker_active ? QTStr("Basic.Stats.NVENC.WorkerActive")
						 : QTStr("Basic.Stats.NVENC.WorkerStopped"))
			.arg(stats.async_completion_enabled ? QTStr("Basic.Stats.NVENC.AsyncCompletion")
							    : QTStr("Basic.Stats.NVENC.WorkerCompletion"))
			.arg(stats.iterative ? QTStr("Basic.Stats.NVENC.IterativeMode")
					     : QTStr("Basic.Stats.NVENC.NormalMode"));

		const QString queues = QTStr("Basic.Stats.NVENC.Buffers")
			.arg((qulonglong)stats.input_slots_used).arg((qulonglong)stats.input_slots_capacity)
			.arg(StorageUsagePercent(stats.input_slots_used, stats.input_slots_capacity))
			.arg((qulonglong)stats.deferred_slots_used).arg((qulonglong)stats.deferred_slots_capacity)
			.arg(StorageUsagePercent(stats.deferred_slots_used, stats.deferred_slots_capacity))
			.arg((qulonglong)stats.submission_queue_used).arg((qulonglong)stats.submission_queue_capacity)
			.arg(StorageUsagePercent(stats.submission_queue_used, stats.submission_queue_capacity))
			.arg((qulonglong)stats.nvenc_in_flight).arg((qulonglong)stats.nvenc_capacity)
			.arg(StorageUsagePercent(stats.nvenc_in_flight, stats.nvenc_capacity))
			.arg((qulonglong)stats.completion_pending)
			.arg(stats.completion_processing ? QTStr("Basic.Stats.NVENC.Processing")
							 : QTStr("Basic.Stats.NVENC.Idle"));
		const QString sharedGpu = !stats.shared_gpu_snapshot_valid
			? QTStr("Basic.Stats.NVENC.SharedGPUDeferred")
			: (stats.shared_gpu_pool_present
			? QTStr("Basic.Stats.NVENC.SharedGPU")
				  .arg((qulonglong)stats.shared_gpu_surfaces_in_use)
				  .arg((qulonglong)stats.shared_gpu_surface_capacity)
				  .arg((qulonglong)stats.shared_gpu_queue_depth)
				  .arg((qulonglong)stats.shared_gpu_surfaces_available)
				  .arg((qulonglong)stats.shared_gpu_surfaces_retired)
				  .arg((qulonglong)stats.shared_gpu_producers)
				  .arg((qulonglong)stats.shared_gpu_active_encoders)
				  .arg((qulonglong)stats.shared_gpu_sequence_backlog)
				  .arg(stats.shared_gpu_overflowed ? QTStr("Basic.Stats.NVENC.Overflowed")
							   : QTStr("Basic.Stats.NVENC.NotOverflowed"))
				  .arg((qulonglong)stats.shared_gpu_fanout_avg_us)
				  .arg((qulonglong)stats.shared_gpu_fanout_max_us)
				  .arg((qulonglong)stats.shared_gpu_fanout_failures)
			: QTStr("Basic.Stats.NVENC.SharedGPUInactive"));
		const QString sharedGpuMemory = !stats.shared_gpu_snapshot_valid
			? QTStr("Basic.Stats.NVENC.SharedGPUMemoryDeferred")
			: (!stats.shared_gpu_memory_budget_valid
				   ? QTStr("Basic.Stats.NVENC.SharedGPUMemoryUnknown")
					     .arg(FormatStorageBytes(stats.shared_gpu_pool_allocated_bytes))
					     .arg(FormatStorageBytes(stats.shared_gpu_pool_budget_bytes))
					     .arg(FormatStorageBytes(stats.shared_gpu_pool_peak_allocated_bytes))
					     .arg((qulonglong)stats.shared_gpu_pool_growth_successes)
					     .arg((qulonglong)stats.shared_gpu_pool_growth_requests)
					     .arg((qulonglong)stats.shared_gpu_pool_growth_failures)
					     .arg((qulonglong)stats.shared_gpu_pool_allocation_count)
					     .arg((qulonglong)stats.shared_gpu_pool_release_count)
					     .arg((qulonglong)stats.shared_gpu_pool_growth_budget_denials)
				   : QTStr("Basic.Stats.NVENC.SharedGPUMemory")
					     .arg(FormatStorageBytes(stats.shared_gpu_pool_allocated_bytes))
					     .arg(FormatStorageBytes(stats.shared_gpu_pool_budget_bytes))
					     .arg(FormatStorageBytes(stats.shared_gpu_pool_peak_allocated_bytes))
					     .arg(FormatStorageBytes(stats.shared_gpu_adapter_budget_bytes))
					     .arg(FormatStorageBytes(stats.shared_gpu_adapter_usage_bytes))
					     .arg(FormatStorageBytes(stats.shared_gpu_adapter_headroom_bytes))
					     .arg((qulonglong)stats.shared_gpu_pool_growth_successes)
					     .arg((qulonglong)stats.shared_gpu_pool_growth_requests)
					     .arg((qulonglong)stats.shared_gpu_pool_growth_failures)
					     .arg((qulonglong)stats.shared_gpu_pool_allocation_count)
					     .arg((qulonglong)stats.shared_gpu_pool_release_count)
					     .arg((qulonglong)stats.shared_gpu_pool_growth_budget_denials));
		const QString lane = !stats.lane_snapshot_valid
			? QTStr("Basic.Stats.NVENC.LaneDeferred")
			: (stats.lane_present
			   ? QTStr("Basic.Stats.NVENC.Lane")
				     .arg((qulonglong)stats.lane_surfaces_in_use)
				     .arg((qulonglong)stats.lane_surface_capacity)
				     .arg((qulonglong)stats.lane_queue_depth)
				     .arg((qulonglong)stats.lane_queue_peak)
				     .arg((qulonglong)stats.lane_surfaces_available)
				     .arg((qulonglong)stats.lane_surfaces_retired)
				     .arg(stats.lane_worker_active ? QTStr("Basic.Stats.NVENC.WorkerActive")
							     : QTStr("Basic.Stats.NVENC.WorkerStopped"))
				     .arg(stats.lane_worker_processing ? QTStr("Basic.Stats.NVENC.Processing")
								    : QTStr("Basic.Stats.NVENC.Idle"))
				     .arg((qulonglong)stats.lane_dispatch_references)
				     .arg((qulonglong)stats.lane_dispatched_sequence)
				     .arg((qulonglong)stats.lane_completed_sequence)
				     .arg(stats.lane_overflowed ? QTStr("Basic.Stats.NVENC.Overflowed")
							 : QTStr("Basic.Stats.NVENC.NotOverflowed"))
				     .arg(stats.lane_failed ? QTStr("Basic.Stats.NVENC.Overflowed")
						    : QTStr("Basic.Stats.NVENC.NotOverflowed"))
				     .arg((qulonglong)stats.lane_callback_avg_us)
				     .arg((qulonglong)stats.lane_callback_max_us)
				     .arg((qulonglong)stats.lane_dispatch_failures)
				     .arg((qulonglong)stats.lane_queue_saturations)
				     .arg((qulonglong)stats.lane_callback_failures)
			   : QTStr("Basic.Stats.NVENC.LaneInactive"));
		const QString flow = QTStr("Basic.Stats.NVENC.Flow")
			.arg((qulonglong)stats.requests_queued).arg((qulonglong)stats.submissions_accepted)
			.arg((qulonglong)stats.packets_produced).arg(FormatStorageBytes(stats.bytes_produced))
			.arg((qulonglong)stats.callback_failures).arg((qulonglong)stats.submission_errors)
			.arg((qulonglong)stats.completion_timeouts);
		const QString coreDelivery = stats.core_video_snapshot_valid
			? QTStr("Basic.Stats.NVENC.CoreDelivery")
				  .arg((qulonglong)stats.core_video_packets_received)
				  .arg(FormatStorageBytes(stats.core_video_bytes_received))
				  .arg((qulonglong)stats.core_video_packet_dispatches)
				  .arg((qulonglong)stats.core_video_callback_invocations)
				  .arg((qulonglong)stats.core_video_dispatch_avg_us)
				  .arg((qulonglong)stats.core_video_dispatch_max_us)
			: QTStr("Basic.Stats.NVENC.CoreDeliveryDeferred");
		const QString timing = QTStr("Basic.Stats.NVENC.Timing")
			.arg((qulonglong)stats.queue_dispatch_avg_us).arg((qulonglong)stats.queue_dispatch_max_us)
			.arg((qulonglong)stats.encode_call_avg_us).arg((qulonglong)stats.encode_call_max_us)
			.arg((qulonglong)stats.submit_completion_avg_us).arg((qulonglong)stats.submit_completion_max_us)
			.arg((qulonglong)stats.bitstream_lock_avg_us).arg((qulonglong)stats.bitstream_lock_max_us);

		const char *bottleneckKey = "Basic.Stats.NVENC.Bottleneck.None";
		switch (stats.bottleneck) {
		case OBS_ENCODER_VIDEO_PIPELINE_WORKER_FAILED:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.WorkerFailed";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_INPUT_RETENTION_FULL:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.RetentionFull";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_NVENC_RING_FULL:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.RingFull";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_SUBMISSION_QUEUE_BACKED_UP:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.SubmissionBackedUp";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_INPUT_SURFACES_OCCUPIED:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.SurfacesOccupied";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_COMPLETION_QUEUE_BACKED_UP:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.CompletionBackedUp";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_SHARED_GPU_POOL_EXHAUSTED:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.SharedGPUPoolExhausted";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_SHARED_GPU_QUEUE_BACKED_UP:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.SharedGPUQueueBackedUp";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_ENCODER_LANE_POOL_EXHAUSTED:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.EncoderLanePoolExhausted";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_ENCODER_LANE_QUEUE_BACKED_UP:
			bottleneckKey = "Basic.Stats.NVENC.Bottleneck.EncoderLaneQueueBackedUp";
			break;
		case OBS_ENCODER_VIDEO_PIPELINE_NO_PRESSURE:
		default:
			break;
		}
		const QString pressure = QTStr("Basic.Stats.NVENC.Bottleneck").arg(QTStr(bottleneckKey));
		row.label->setText(heading + QLatin1Char('\n') + mode + QLatin1Char('\n') +
				   queues + QLatin1Char('\n') + sharedGpu + QLatin1Char('\n') + sharedGpuMemory +
				   QLatin1Char('\n') + lane + QLatin1Char('\n') + flow + QLatin1Char('\n') + coreDelivery +
				   QLatin1Char('\n') +
				   timing + QLatin1Char('\n') + pressure);

		row.inputProgress->setValue(StorageUsagePercent(stats.input_slots_used, stats.input_slots_capacity));
		row.deferredProgress->setValue(
			StorageUsagePercent(stats.deferred_slots_used, stats.deferred_slots_capacity));
		row.submissionProgress->setValue(
			StorageUsagePercent(stats.submission_queue_used, stats.submission_queue_capacity));
		row.inFlightProgress->setValue(StorageUsagePercent(stats.nvenc_in_flight, stats.nvenc_capacity));
		row.sharedGpuProgress->setValue(stats.shared_gpu_snapshot_valid && stats.shared_gpu_pool_present
							 ? StorageUsagePercent(stats.shared_gpu_surfaces_in_use,
									       stats.shared_gpu_surface_capacity)
							 : 0);
		row.sharedGpuProgress->setFormat(!stats.shared_gpu_snapshot_valid
							 ? QTStr("Basic.Stats.NVENC.SharedGPUDeferred")
							 : (stats.shared_gpu_pool_present
								    ? QTStr("Basic.Stats.NVENC.SharedGPUProgress")
								    : QTStr("Basic.Stats.NVENC.SharedGPUInactive")));
		row.sharedGpuMemoryProgress->setValue(
			stats.shared_gpu_snapshot_valid
				? StorageUsagePercent(stats.shared_gpu_pool_allocated_bytes, stats.shared_gpu_pool_budget_bytes)
				: 0);
		row.sharedGpuMemoryProgress->setFormat(!stats.shared_gpu_snapshot_valid
							 ? QTStr("Basic.Stats.NVENC.SharedGPUMemoryDeferred")
							 : QTStr("Basic.Stats.NVENC.SharedGPUMemoryProgress"));
		row.laneProgress->setValue(stats.lane_snapshot_valid && stats.lane_present
						    ? StorageUsagePercent(stats.lane_surfaces_in_use,
									   stats.lane_surface_capacity)
						    : 0);
		row.laneProgress->setFormat(!stats.lane_snapshot_valid
						 ? QTStr("Basic.Stats.NVENC.LaneDeferred")
						 : (stats.lane_present ? QTStr("Basic.Stats.NVENC.LaneProgress")
									: QTStr("Basic.Stats.NVENC.LaneInactive")));
		const char *style = stats.output_failed ? "text-danger"
						    : (stats.bottleneck != OBS_ENCODER_VIDEO_PIPELINE_NO_PRESSURE
							       ? "text-warning" : "");
		setClasses(row.label, style);
		row.container->show();
	}
	for (int i = supportedCount; i < nvencStatsRows.size(); i++) {
		nvencStatsRows[i].label->clear();
		nvencStatsRows[i].container->hide();
	}
	videoEncoderStatus->setText(supportedCount
		? QTStr("Basic.Stats.NVENC.Monitoring").arg(supportedCount)
		: QTStr("Basic.Stats.NVENC.Empty"));
}

void OBSBasicStats::UpdateAudioStats(obs_output_t *stream, obs_output_t *record)
{
	struct AudioEncoderEntry {
		obs_encoder_t *encoder;
		QString outputNames;
	};
	QList<AudioEncoderEntry> entries;
	auto collect = [&entries](obs_output_t *output, const QString &outputName) {
		if (!output)
			return;
		for (size_t i = 0; i < MAX_OUTPUT_AUDIO_ENCODERS; i++) {
			obs_encoder_t *encoder = obs_output_get_audio_encoder(output, i);
			if (!encoder)
				continue;
			int found = -1;
			for (int j = 0; j < entries.size(); j++) {
				if (entries[j].encoder == encoder) {
					found = j;
					break;
				}
			}
			if (found < 0)
				entries.push_back({encoder, outputName});
			else if (!entries[found].outputNames.contains(outputName))
				entries[found].outputNames += QStringLiteral(" + ") + outputName;
		}
	};
	collect(stream, QTStr("Basic.Stats.Output.Stream"));
	collect(record, QTStr("Basic.Stats.Output.Recording"));
	audioStatus->setText(entries.isEmpty()
		? QTStr("Basic.Stats.Audio.Empty")
		: QTStr("Basic.Stats.Audio.Monitoring").arg(entries.size()));

	/* Stream and recording can each expose MAX_OUTPUT_AUDIO_ENCODERS tracks.
	 * Grow the stats rows to the actual distinct encoder count instead of
	 * silently hiding every encoder after the original fixed twelve. */
	while (audioStatsRows.size() < entries.size()) {
		AudioStatsRow row;
		row.label = new QLabel(audioGroup);
		row.label->setWordWrap(true);
		row.label->hide();
		audioLayout->addWidget(row.label);
		audioStatsRows.push_back(row);
	}

	const uint64_t nowNs = os_gettime_ns();
	for (int i = 0; i < audioStatsRows.size(); i++) {
		AudioStatsRow &row = audioStatsRows[i];
		if (i >= entries.size()) {
			row.encoderIdentity = 0;
			row.lastInputSamples = 0;
			row.lastPackets = 0;
			row.lastBytes = 0;
			row.lastSampleNs = 0;
			row.label->clear();
			row.label->hide();
			continue;
		}

		obs_encoder_t *encoder = entries[i].encoder;
		struct obs_encoder_audio_stats stats = {};
		/* Never make the Stats dock wait for the audio callback thread. Keep
		 * the previous row and rate baseline when this refresh is contended. */
		if (!obs_encoder_try_get_audio_stats(encoder, &stats))
			continue;

		const quintptr identity = reinterpret_cast<quintptr>(encoder);
		const uint32_t sampleRate = obs_encoder_get_sample_rate(encoder);
		const size_t frameSize = obs_encoder_get_frame_size(encoder);
		const bool resetSample = row.encoderIdentity != identity || !row.lastSampleNs ||
			stats.input_samples < row.lastInputSamples || stats.packets_produced < row.lastPackets ||
			stats.bytes_produced < row.lastBytes || nowNs <= row.lastSampleNs;
		long double elapsed = 0.0l, inputRate = 0.0l, packetRate = 0.0l, outputKbps = 0.0l;
		if (!resetSample) {
			elapsed = (long double)(nowNs - row.lastSampleNs) / 1000000000.0l;
			if (elapsed > 0.0l) {
				inputRate = (long double)(stats.input_samples - row.lastInputSamples) / elapsed;
				packetRate = (long double)(stats.packets_produced - row.lastPackets) / elapsed;
				outputKbps = (long double)(stats.bytes_produced - row.lastBytes) * 8.0l / elapsed / 1000.0l;
			}
		}
		row.encoderIdentity = identity;
		row.lastInputSamples = stats.input_samples;
		row.lastPackets = stats.packets_produced;
		row.lastBytes = stats.bytes_produced;
		row.lastSampleNs = nowNs;

		const long double bufferedMs = sampleRate ? (long double)stats.buffered_samples * 1000.0l / sampleRate : 0.0l;
		const long double peakBufferedMs = sampleRate ? (long double)stats.peak_buffered_samples * 1000.0l / sampleRate : 0.0l;
		const long double encodeAvgMs = stats.encode_calls
			? (long double)stats.encode_time_ns_total / stats.encode_calls / 1000000.0l : 0.0l;
		const long double encodeMaxMs = (long double)stats.encode_time_ns_max / 1000000.0l;
		const long double receiveAvgMs = stats.input_callbacks
			? (long double)stats.receive_callback_time_ns_total / stats.input_callbacks / 1000000.0l : 0.0l;
		const long double dispatchAvgMs = stats.packet_dispatches
			? (long double)stats.packet_dispatch_time_ns_total / stats.packet_dispatches / 1000000.0l : 0.0l;
		const long double dispatchMaxMs = (long double)stats.packet_dispatch_time_ns_max / 1000000.0l;

		QString line = QTStr("Basic.Stats.Audio.Row")
			.arg(entries[i].outputNames, QString::fromUtf8(obs_encoder_get_name(encoder)))
			.arg((qulonglong)obs_encoder_get_mixer_index(encoder) + 1)
			.arg(QString::fromUtf8(obs_encoder_get_codec(encoder)))
			.arg(sampleRate).arg((qulonglong)frameSize)
			.arg((double)inputRate, 0, 'f', 0)
			.arg((double)bufferedMs, 0, 'f', 2).arg((double)peakBufferedMs, 0, 'f', 2)
			.arg((qulonglong)stats.sync_wait_callbacks).arg((qulonglong)stats.sync_wait_samples)
			.arg((qulonglong)stats.paused_samples)
			.arg((qulonglong)stats.encode_calls).arg((qulonglong)stats.encode_failures)
			.arg((double)encodeAvgMs, 0, 'f', 3).arg((double)encodeMaxMs, 0, 'f', 3)
			.arg((double)receiveAvgMs, 0, 'f', 3)
			.arg((double)packetRate, 0, 'f', 1).arg((double)outputKbps, 0, 'f', 1)
			.arg((qulonglong)stats.packets_produced).arg((qulonglong)stats.bytes_produced)
			.arg((double)dispatchAvgMs, 0, 'f', 3).arg((double)dispatchMaxMs, 0, 'f', 3)
			.arg((qulonglong)stats.packet_callback_invocations)
			.arg((qulonglong)stats.flush_calls).arg((qulonglong)stats.flush_packets)
			.arg((qulonglong)stats.flush_failures).arg((qulonglong)stats.flush_drained)
			.arg((qulonglong)stats.trailing_samples_on_stop);
		row.label->setText(line);
		row.label->show();
	}
}

void OBSBasicStats::OutputLabels::Update(obs_output_t *output, bool rec)
{
	uint64_t totalBytes = output ? obs_output_get_total_bytes(output) : 0;
	uint64_t curTime = os_gettime_ns();
	uint64_t bytesSent = totalBytes;

	if (bytesSent < lastBytesSent) {
		bytesSent = 0;
	}
	if (bytesSent == 0) {
		lastBytesSent = 0;
	}

	uint64_t bitsBetween = (bytesSent - lastBytesSent) * 8;
	long double timePassed = (long double)(curTime - lastBytesSentTime) / 1000000000.0l;
	kbps = (long double)bitsBetween / timePassed / 1000.0l;

	if (timePassed < 0.01l) {
		kbps = 0.0l;
	}

	QString str = QTStr("Basic.Stats.Status.Inactive");
	QString styling;
	bool active = output ? obs_output_active(output) : false;
	if (rec) {
		if (active) {
			str = QTStr("Basic.Stats.Status.Recording");
		}
	} else {
		if (active) {
			bool reconnecting = output ? obs_output_reconnecting(output) : false;

			if (reconnecting) {
				str = QTStr("Basic.Stats.Status.Reconnecting");
				styling = "text-danger";
			} else {
				str = QTStr("Basic.Stats.Status.Live");
				styling = "text-success";
			}
		}
	}

	status->setText(str);
	setClasses(status, styling);

	long double num = (long double)totalBytes / (1024.0l * 1024.0l);
	const char *unit = "MiB";
	if (num > 1024) {
		num /= 1024;
		unit = "GiB";
	}
	megabytesSent->setText(QString("%1 %2").arg(num, 0, 'f', 1).arg(unit));

	num = kbps;
	unit = "kb/s";
	if (num >= 10'000) {
		num /= 1000;
		unit = "Mb/s";
	}
	bitrate->setText(QString("%1 %2").arg(num, 0, 'f', 0).arg(unit));

	if (!rec) {
		int total = output ? obs_output_get_total_frames(output) : 0;
		int dropped = output ? obs_output_get_frames_dropped(output) : 0;

		if (total < first_total || dropped < first_dropped) {
			first_total = 0;
			first_dropped = 0;
		}

		total -= first_total;
		dropped -= first_dropped;

		num = total ? (long double)dropped / (long double)total * 100.0l : 0.0l;

		str = QString("%1 / %2 (%3%)")
			      .arg(QString::number(dropped), QString::number(total), QString::number(num, 'f', 1));
		droppedFrames->setText(str);

		if (num > 5.0l) {
			setClasses(droppedFrames, "text-danger");
		} else if (num > 1.0l) {
			setClasses(droppedFrames, "text-warning");
		} else {
			setClasses(droppedFrames, "");
		}
	}

	lastBytesSent = bytesSent;
	lastBytesSentTime = curTime;
}

void OBSBasicStats::OutputLabels::Reset(obs_output_t *output)
{
	if (!output) {
		return;
	}

	first_total = obs_output_get_total_frames(output);
	first_dropped = obs_output_get_frames_dropped(output);
}

void OBSBasicStats::showEvent(QShowEvent *)
{
	timer.start(TIMER_INTERVAL);
}

void OBSBasicStats::hideEvent(QHideEvent *)
{
	timer.stop();
}
