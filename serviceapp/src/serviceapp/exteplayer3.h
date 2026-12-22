#ifndef __exteplayer3_h
#define __exteplayer3_h
#include <lib/base/eerror.h>
#include "extplayer.h"

#define EXT3_GRAPHIC_SUB_DIR    "/tmp/serviceapp_subs"
#define EXT3_GRAPHIC_SUB_WIDTH  1280
#define EXT3_GRAPHIC_SUB_HEIGHT 720

struct ExtEplayer3Options
{
	bool aacSwDecoding;
	bool dtsSwDecoding;
	bool wmaSwDecoding;
	bool lpcmInjection;
	bool downmix;
	int hlsQualityMode; /* 0 = auto, 1 = lowest, 2 = highest */
	bool hlsAudioDefaultOnly;
	bool debugLoggingEnabled;
	bool pcmAudioExportEnabled;
	bool liveSyncEnabled;
	int dtsTranscoding;     /* 0 = off, 1 = AC-3, 2 = E-AC-3 */
	int truehdTranscoding;  /* 0 = off, 1 = AC-3, 2 = E-AC-3 */
	bool aacHeTranscoding;  /* false = off, true = AAC-LC */
	ExtEplayer3Options():
		aacSwDecoding(false),
		dtsSwDecoding(false),
		wmaSwDecoding(false),
		lpcmInjection(false),
		downmix(false),
		hlsQualityMode(0),
		hlsAudioDefaultOnly(false),
		debugLoggingEnabled(false),
		pcmAudioExportEnabled(false),
		liveSyncEnabled(false),
		dtsTranscoding(0),
		truehdTranscoding(0),
		aacHeTranscoding(false) {};
};

// Liefert das aktuelle "HLS/DASH start quality"-Setting fuer das
// serviceexteplayer3-Profil (0=auto, 1=lowest, 2=highest, siehe
// ExtEplayer3Options oben). g_ExtEplayer3OptionsServiceExt3 selbst ist
// static in serviceapp.cpp - dieser Getter ist der einzige Zugriffspunkt
// fuer andere Uebersetzungseinheiten (z.B. serviceapprecord.cpp fuer die
// DASH-Aufnahme-Stream-Auswahl).
int getServiceExt3HlsQualityMode();

class ExtEplayer3: public PlayerApp, public BasePlayer
{
	ExtEplayer3Options mPlayerOptions;
	std::string mGraphicSubDir;
	bool mErrorReported;
	bool mSeekMs;
	bool mLiveStream;
	bool mCoverWritten;
	void removeGraphicSubDir();
	void removeCoverFile();
	void handleProcessStopped(int retval);
	void handleJsonOutput(cJSON* json);
	std::vector<std::string> buildCommand();
public:
	ExtEplayer3(ExtEplayer3Options& options): PlayerApp(STD_ERROR), mErrorReported(false), mSeekMs(false), mLiveStream(false), mCoverWritten(false)
	{
		mPlayerOptions = options;
	}
	~ExtEplayer3();
	int start(eMainloop *context);
	bool processRunning() { return PlayerApp::processRunning(); }
	void setLiveStream(bool live) { mLiveStream = live; }
	const char *getBackendName() { return "exteplayer3"; }

	int sendStop();
	int sendForceStop();
	int sendPause();
	int sendResume();
	int sendFastForward(int speed);
	int sendUpdateLength();
	int sendUpdatePosition();
	int sendUpdateAudioTracksList();
	int sendUpdateAudioTrackCurrent();
	int sendAudioSelectTrack(int trackId);
	int sendAudioChannel(int channel);
	int sendUpdateSubtitleTracksList();
	int sendUpdateSubtitleTrackCurrent();
	int sendSubtitleSelectTrack(int trackId);
	int sendSubtitleForcedOnly(bool on);
	int sendSeekTo(int seconds);
	int sendSeekToMs(int mseconds);
	int sendSeekRelative(int seconds);
};
#endif
