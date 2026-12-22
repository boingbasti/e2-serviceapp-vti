#ifndef __serviceapp_h
#define __serviceapp_h

class Event;

#include <limits>
#include <set>
#include <lib/service/iservice.h>
#include <lib/base/ebase.h>
#include <lib/base/message.h>
#include <lib/base/thread.h>
#include <lib/dvb/subtitle.h>

#include "common.h"
#include "extplayer.h"
#include "m3u8.h"

/* Werte fuer eServiceAppOptions::autoTurnOnSubtitles. Frueher ein reines
 * bool (automatisch die erste gefundene Spur einschalten oder nicht) - jetzt
 * ein int, um zusaetzlich "nur Forced-Spuren automatisch einschalten" zu
 * unterscheiden, ohne die bestehende Python<->C++-Bruecke (PyArg_ParseTuple)
 * inkompatibel zu machen (int(False)==0, int(True)==1 bleiben gueltig). */
enum
{
	SUBTITLE_AUTO_OFF = 0,
	SUBTITLE_AUTO_FORCED = 1,
	SUBTITLE_AUTO_ALL = 2
};

struct eServiceAppOptions
{
	int autoTurnOnSubtitles;
	bool preferEmbeddedSubtitles;
	bool HLSExplorer;
	bool autoSelectStream;
	unsigned int connectionSpeedInKb;
	bool HLSAudioFilter;
	eServiceAppOptions():
		autoTurnOnSubtitles(SUBTITLE_AUTO_ALL),
		preferEmbeddedSubtitles(false),
		HLSExplorer(true),
		autoSelectStream(true),
		connectionSpeedInKb(std::numeric_limits<unsigned int>::max()),
		HLSAudioFilter(true)
	{};
};

class eServiceApp: public iPlayableService, public iPauseableService, public iServiceInformation,
	public iSeekableService, public iAudioTrackSelection, public iAudioChannelSelection,
	public iSubtitleOutput, public iSubserviceList, public iCueSheet, public iRdsDecoder
{
	DECLARE_REF(eServiceApp);

	eServiceReference m_ref;

	std::vector<eServiceReference> m_subserviceref_vec;
	std::vector<M3U8StreamInfo> m_subservice_vec;
	bool m_subservices_checked;
	void fillSubservices();

	SigC::Slot2<void,iPlayableService*,int> m_event_slot;
	bool m_has_event_slot;
	eServiceAppOptions *options;
	PlayerBackend *player;
	BasePlayer *extplayer;
	std::string cmd;

	bool m_paused;
	int m_framerate, m_width, m_height, m_progressive;

	std::string m_radiotext, m_rtptext, m_meta_title, m_meta_artist;
	void recvMetadata(const std::string &radiotext, const std::string &title, const std::string &artist);

	typedef std::map<uint32_t, subtitleMessage> subtitle_pages_map;
	typedef std::pair<uint32_t, subtitleMessage> subtitle_pages_map_pair;
	typedef std::map<SubtitleTrack, subtitleStream> subtitle_track_stream_map;

	std::vector<SubtitleTrack> m_subtitle_tracks;
	std::vector<subtitleStream> m_subtitle_streams;

	subtitle_pages_map m_embedded_subtitle_pages;
	subtitle_pages_map const *m_subtitle_pages;
	SubtitleTrack m_selected_subtitle_track;
	bool m_has_selected_subtitle_track;
	subtitleMessage const *m_prev_subtitle_message;
	ePtr<eTimer> m_subtitle_sync_timer;
	iSubtitleUser *m_subtitle_widget;
	SubtitleManager m_subtitle_manager;
	pts_t m_prev_subtitle_fps;
	ePtr<eTimer> m_event_updated_info_timer;

	pts_t m_prev_decoder_time;
	int m_decoder_time_valid_state;

	ssize_t getTrackPosition(const SubtitleTrack &track);
	void addEmbeddedTrack(std::vector<struct SubtitleTrack> &, subtitleStream &s, int pid);
	void addExternalTrack(std::vector<struct SubtitleTrack> &, int pid, std::string lang, std::string path);
	static bool isEmbeddedTrack(const SubtitleTrack &track);
	static bool isExternalTrack(const SubtitleTrack &track);
	void pullSubtitles();
	void discardQueuedSubtitles();
	void addSubtitles(std::queue<subtitleMessage> &pulled);
	void pushSubtitles();

	/* Grafische Untertitel (PGS, DVB, XSUB ueber exteplayer3 -G):
	 * m_graphic_page haelt die aktuelle Seite im Speicher, da VTi eine
	 * eDVBSubtitlePage nach 7,5 s automatisch ausblendet (Refreshtimer 5 s). */
	eDVBSubtitlePage m_graphic_page;
	bool m_graphic_shown;
	bool m_pango_shown;
	uint32_t m_graphic_start_ms;
	uint32_t m_graphic_end_ms;
	int64_t m_graphic_shown_at;
	int m_forced_only_pid;
	bool m_forced_only_active;
	void addGraphicSubtitle(const subtitleMessage &sub);
	void removePastGraphicSubtitles(int32_t decoder_ms);
	void showGraphicSubtitle(const subtitleMessage &sub);
	void hideGraphicSubtitle();
	void hideTextSubtitle();
	void updateGraphicSubtitle(int32_t decoder_ms, int32_t &next_timer);
	void clearEmbeddedSubtitlePages(bool hide, const std::set<std::string> *keep = NULL);

	void signalEventUpdatedInfo();

#ifdef HAVE_EPG
	ePtr<eTimer> m_nownext_timer;
	ePtr<eServiceEvent> m_event_now, m_event_next;
	Event *m_event_now_raw;
	Event *m_event_next_raw;
	void updateEpgCacheNowNext();
#endif
	void gotExtPlayerMessage(int message);

	// Static wrappers für bind-basierte Slots (SigC::Object ABI-Umgehung)
	// bind() bindet das LETZTE Argument → self* muss LETZTER Parameter sein
	static void s_pushSubtitles(eServiceApp *self) { self->pushSubtitles(); }
	static void s_signalEventUpdatedInfo(eServiceApp *self) { self->signalEventUpdatedInfo(); }
	static void s_gotExtPlayerMessage(int msg, eServiceApp *self) { self->gotExtPlayerMessage(msg); }
	static void s_liveReconnect(eServiceApp *self) { self->liveReconnect(); }
	static void s_checkLiveRestart(eServiceApp *self) { self->checkLiveRestart(); }
#ifdef HAVE_EPG
	static void s_updateEpgCacheNowNext(eServiceApp *self) { self->updateEpgCacheNowNext(); }
#endif

	eTimer *my_subtitle_sync_timer;
	eTimer *my_event_updated_info_timer;
	eTimer *my_live_reconnect_timer;
	eTimer *my_live_check_timer;
#ifdef HAVE_EPG
	eTimer *my_nownext_timer;
#endif

	/* Live-Reconnect fuer abbrechende Netzwerk-Streams ohne Laengenangabe
	 * (oe-mirrors/serviceapp 7599249 + ddcbb83): nach Abbruch bis zu 10x neu
	 * verbinden, mit Schutz gegen Endlosschleifen bei VOD-Dateien ohne Laenge. */
	bool m_stopping;
	bool m_player_started;
	time_t m_player_start_time;
	int m_live_reconnects;
	int m_clean_ends;
	int m_last_clean_end_ms;
	bool m_ffmpeg_reconnect;
	bool m_not_live;
	bool m_reconnected;
	bool m_reconnect_subtitle;
	int m_reconnect_audio_track;
	int m_reconnect_channel;
	std::string m_audio_cache_key;
	int m_cached_audio_track;
	pts_t m_max_position;
	void restoreCachedAudioTrack();
	void saveAudioTrack(int track);
	bool isLiveStream();
	bool isNonSeekableLiveStream() const;
	bool isPermanentPlayerError();
	void liveReconnect();
	void checkLiveRestart();

	// iCueSheet: rein lokale Marker-/Resume-Verwaltung, kein Nachbau von
	// eDVBServicePlays cutlistToCuesheet() (DVB-Hardware-Trickplay-Skip) -
	// exteplayer3 hat dafuer keine Entsprechung, ein Nachbau ueber
	// Positions-Polling+Seek waere unnoetiges Risiko fuer ungefordertes
	// Verhalten. Nur Speicherung/Anzeige der Marker, kein Auto-Skip.
	struct cueEntry
	{
		pts_t where;
		unsigned int what; // iCueSheet_ENUMS: 0=cutIn,1=cutOut,2=cutMark, 3=letzte Wiedergabeposition (undokumentiert)
		bool operator<(const struct cueEntry &o) const { return where < o.where; }
		cueEntry(const pts_t &where, unsigned int what): where(where), what(what) {}
	};
	std::multiset<cueEntry> m_cue_entries;
	std::set<pts_t> m_chapter_marks;
	std::set<pts_t> m_file_mark_pts;
	bool m_cuesheet_changed;
	int m_cutlist_enabled;
	bool isLocalFile() const;
	void loadCuesheet();
	void saveCuesheet();

public:
	eServiceApp(eServiceReference ref);
	~eServiceApp();

	// iPlayableService
	RESULT connectEvent(const Slot2<void,iPlayableService*,int> &event, ePtr<eConnection> &connection);
	RESULT start();
	RESULT stop();
#if OPENPLI_ISERVICE_VERSION > 1
	RESULT setTarget(int target, bool noaudio=false){return -1;}
#else
	RESULT setTarget(int target){return -1;}
#endif
	RESULT seek(ePtr<iSeekableService> &ptr){ ptr=this; return 0;};
	RESULT pause(ePtr<iPauseableService> &ptr){ ptr=this; return 0;};
	RESULT audioTracks(ePtr<iAudioTrackSelection> &ptr) { ptr=this; return 0;};
	RESULT audioChannel(ePtr<iAudioChannelSelection> &ptr) { ptr=this; return 0;};
	RESULT info(ePtr<iServiceInformation> &ptr) { ptr=this; return 0;};
	RESULT subServices(ePtr<iSubserviceList> &ptr){ ptr=this; return 0;};
	RESULT frontendInfo(ePtr<iFrontendInformation> &ptr){ ptr=0; return -1;};
	RESULT timeshift(ePtr<iTimeshiftService> &ptr){ ptr=0; return -1;};
	RESULT tap(ePtr<iTapService> &ptr) { ptr = nullptr; return -1; };
	RESULT cueSheet(ePtr<iCueSheet> &ptr);
	RESULT subtitle(ePtr<iSubtitleOutput> &ptr){ ptr=this; return 0;};
	RESULT audioDelay(ePtr<iAudioDelay> &ptr){ ptr=0; return -1;};
	RESULT rdsDecoder(ePtr<iRdsDecoder> &ptr){ ptr=this; return 0;};
	RESULT stream(ePtr<iStreamableService> &ptr){ ptr=0; return -1;};
	RESULT streamed(ePtr<iStreamedService> &ptr){ ptr=0; return -1;};
	RESULT keys(ePtr<iServiceKeys> &ptr){ ptr=0; return -1;};
	void setQpipMode(bool value, bool audio){};

	// iPausableService
	RESULT pause();
	RESULT unpause();
	RESULT setSlowMotion(int ratio);
	RESULT setFastForward(int ratio);

	// iSeekableService
	RESULT getLength(pts_t &SWIG_OUTPUT);
	RESULT seekTo(pts_t to);
	RESULT seekRelative(int direction, pts_t to);
	RESULT getPlayPosition(pts_t &SWIG_OUTPUT);
	RESULT setTrickmode(int trick);
	RESULT isCurrentlySeekable();

	// iCueSheet
	PyObject *getCutList();
	void setCutList(SWIG_PYOBJECT(ePyObject) list);
	void setCutListEnable(int enable);

	// iRdsDecoder: Webradio-/Stream-Metadaten (ICY StreamTitle, ID3-Tags)
	// werden hierueber angezeigt, siehe recvMetadata().
	std::string getText(int x = RadioText);
	void showRassSlidePicture() {}
	void showRassInteractivePic(int page, int subpage) {}
	SWIG_PYOBJECT(ePyObject) getRassInteractiveMask();

	// iAudioTrackSelection
	int getNumberOfTracks();
	RESULT selectTrack(unsigned int i);
	RESULT getTrackInfo(struct iAudioTrackInfo &, unsigned int n);
	int getCurrentTrack();

	// iAudioChannelSelection
	int getCurrentChannel();
	RESULT selectChannel(int i);

	// iSubtitleOutput
	RESULT enableSubtitles(iSubtitleUser *user, SubtitleTrack &track);
	RESULT disableSubtitles();
	RESULT getCachedSubtitle(SubtitleTrack &track);
	RESULT getSubtitleList(std::vector<SubtitleTrack> &subtitlelist);

	// iSubserviceList
	int getNumberOfSubservices();
	RESULT getSubservice(eServiceReference &subservice, unsigned int n);

	// iServiceInformation
	RESULT getName(std::string &name);
#ifdef HAVE_EPG
	RESULT getEvent(ePtr<eServiceEvent> &evt, int nownext);
#endif
	int getInfo(int w);
	std::string getInfoString(int w);
};

class eServiceFactoryApp;

class eStaticServiceAppInfo: public iStaticServiceInformation
{
	DECLARE_REF(eStaticServiceAppInfo);
	friend class eServiceFactoryApp;
	// Bewusst KEINE zusaetzlichen Member (auch keine, die nur ueber einen
	// eigenen Konstruktor/Destruktor verwaltet werden muessten): Ein frueherer
	// Versuch, hier einen In-Memory-Cache (std::unordered_map + pthread_mutex_t)
	// direkt als Member unterzubringen, hat auf MIPS beim Enigma2-Shutdown
	// einen Absturz in eServiceFactoryApp::~eServiceFactoryApp() ausgeloest
	// (ueber die ePtr<eStaticServiceAppInfo>-Freigabe) - auf ARM unauffaellig,
	// exakt das Muster wie bei den eConnection/eTimer-Faellen weiter oben in
	// dieser Datei. Der FFmpeg-Laengen-Cache lebt deshalb komplett in
	// ffprobe/ffprobe_length.cpp als eigener statischer Zustand, unabhaengig
	// vom Objekt-Layout dieser Klasse.
	eStaticServiceAppInfo(){};
public:
	RESULT getName(const eServiceReference &ref, std::string &name);
	int getLength(const eServiceReference &ref);
	int getInfo(const eServiceReference &ref, int w);
	int isPlayable(const eServiceReference &ref, const eServiceReference &ignore, bool simulate) { return 1; }
	long long getFileSize(const eServiceReference &ref);
	RESULT getEvent(const eServiceReference &ref, ePtr<eServiceEvent> &ptr, time_t start_time);
};

class eServiceFactoryApp: public iServiceHandler
{
	DECLARE_REF(eServiceFactoryApp);
	ePtr<eStaticServiceAppInfo> m_service_info;
public:
	eServiceFactoryApp();
	virtual ~eServiceFactoryApp();
	enum {
		idServiceM2TS = 3,
		idServiceMP3 = 4097,
		idServiceGstPlayer = 5001,
		idServiceExtEplayer3 = 5002
	};

	// iServiceHandler
	RESULT play(const eServiceReference &ref, ePtr<iPlayableService> &ptr);
	RESULT record(const eServiceReference &ref, ePtr<iRecordableService> &ptr);
	RESULT list(const eServiceReference &, ePtr<iListableService> &ptr){ptr=0;return -1;};
	RESULT info(const eServiceReference &, ePtr<iStaticServiceInformation> &ptr){ptr=m_service_info; return 0;};
	RESULT offlineOperations(const eServiceReference &, ePtr<iServiceOfflineOperations> &ptr);
};
#endif
