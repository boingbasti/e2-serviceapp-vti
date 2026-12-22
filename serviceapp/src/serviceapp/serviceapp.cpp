// stat64()/struct stat64/off64_t explizit verfuegbar machen: der Build setzt
// _FILE_OFFSET_BITS=32, wodurch das normale stat() bei Dateien >2GiB mit
// EOVERFLOW fehlschlaegt (real aufgetreten bei sTimeCreate/sFileSize/
// getFileSize unten fuer 6GB+-Dateien). _LARGEFILE64_SOURCE ist unabhaengig
// von _FILE_OFFSET_BITS und ergaenzt nur die *64-Varianten, ohne bestehendes
// Verhalten zu aendern.
#define _LARGEFILE64_SOURCE
#include "Python.h"
#include "frameobject.h"
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <list>
#include <set>
#include <time.h>
#include <unistd.h>
#include <strings.h>
#include <endian.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#include "ffprobe/ffprobe_length.h"

#include <lib/service/service.h>
#include <lib/components/file_eraser.h>
#include <lib/base/init_num.h>
#include <lib/base/init.h>
#include <lib/base/eenv.h>
#include <lib/base/nconfig.h>
#ifdef HAVE_EPG
#include <sigc++/sigc++.h>
namespace sigc {
    using namespace SigC;
    typedef Object trackable;
    typedef Connection connection;

    template <typename T> class slot;
    template <typename R> class slot<R()> : public Slot0<R> { public: slot() {} template <typename T> slot(const T& t) : Slot0<R>(t) {} };
    template <typename R, typename P1> class slot<R(P1)> : public Slot1<R, P1> { public: slot() {} template <typename T> slot(const T& t) : Slot1<R, P1>(t) {} };
    template <typename R, typename P1, typename P2> class slot<R(P1, P2)> : public Slot2<R, P1, P2> { public: slot() {} template <typename T> slot(const T& t) : Slot2<R, P1, P2>(t) {} };

    template <typename T> class signal;
    template <typename R> class signal<R()> : public Signal0<R> { public: signal() {} };
    template <typename R, typename P1> class signal<R(P1)> : public Signal1<R, P1> { public: signal() {} };
    template <typename R, typename P1, typename P2> class signal<R(P1, P2)> : public Signal2<R, P1, P2> { public: signal() {} };
}
#include <lib/dvb/epgcache.h>
#include <dvbsi++/event_information_section.h>
#endif
#include <lib/gui/esubtitle.h>
#include <lib/gdi/epng.h>
#include <lib/dvb/idvb.h>

#include "serviceapp.h"
#include "gstplayer.h"
#include "exteplayer3.h"
#include "serviceapprecord.h"

/* Compile-Zeit-ABI-Pruefung fuer eDVBSubtitleRegion und eDVBSubtitlePage
 * (Werte per Disassembly von eSubtitleWidget::setPage gegen VTi 15 ARM,
 * VTi 15 MIPS und VTi 16 ARM verifiziert). */
typedef char abi_check_dvb_region_size[sizeof(eDVBSubtitleRegion) == 24 ? 1 : -1];
typedef char abi_check_dvb_region_pos[offsetof(eDVBSubtitleRegion, m_position) == 16 ? 1 : -1];
#if defined(_GLIBCXX_USE_CXX11_ABI) && _GLIBCXX_USE_CXX11_ABI == 0
typedef char abi_check_dvb_page_size[sizeof(eDVBSubtitlePage) == 24 ? 1 : -1];
typedef char abi_check_dvb_page_time[offsetof(eDVBSubtitlePage, m_show_time) == 8 ? 1 : -1];
typedef char abi_check_dvb_page_disp[offsetof(eDVBSubtitlePage, m_display_size) == 16 ? 1 : -1];
#else
typedef char abi_check_dvb_page_size[sizeof(eDVBSubtitlePage) == 32 ? 1 : -1];
typedef char abi_check_dvb_page_time[offsetof(eDVBSubtitlePage, m_show_time) == 16 ? 1 : -1];
typedef char abi_check_dvb_page_disp[offsetof(eDVBSubtitlePage, m_display_size) == 24 ? 1 : -1];
#endif

/* eerror.h declares "extern int debugLvl;" for the eDebug()/eLog() macros (checked
   inline on every call when built with -DDEBUG), but the real enigma2 binary does not
   export it in its dynamic symbol table (confirmed via nm -D), so it can never resolve
   at plugin load time. Provide my own local definition so the reference is always
   satisfied within serviceapp.so itself, same pattern as glibc_compat.c. */
int debugLvl = 4; // lvlDebug

/* Master switch for the raw SALOG()/M3ULOG() logging macros (fopen/fprintf/fflush/fclose
   per call, one per source file, ungated by design until now). Controlled by the
   "Debug logging" Setup toggle via serviceapp_set_setting(); off by default to avoid
   filling /tmp (a RAM disk on these boxes) during long playback sessions. */
bool g_debugLoggingEnabled = false;

/* Controls eStaticServiceAppInfo::getLength() (siehe dort): ermittelt die
   reale Laufzeit nie abgespielter Dateien per ffprobe-Header-Scan, u.a.
   fuer Movie-Wall-Ansichten von Drittanbieter-Plugins (AEL, OpenWebif).
   Jede Datei muss dafuer einmal angefasst werden - bei einer grossen
   Bibliothek ueber ein Netzwerk-Share kann sich das deutlich summieren,
   vor allem wenn ein Plugin wie AEL dabei synchron im Hauptthread ueber
   die komplette Sammlung iteriert. Standardmaessig an (das Feature ist
   seit Monaten aktiv, niemand soll es stillschweigend verlieren), ueber
   "Probe recording length (ffprobe)" im Setup abschaltbar. */
bool g_probeMovieLengthEnabled = true;

/* Steuert die "VTi ServiceName.py workaround"-Suppression in
   eStaticServiceAppInfo::getEvent() (siehe dort). Default aus: am bisherigen
   Verhalten soll sich fuer User, die den VTi-eigenen Anzeigefehler
   (Sendername wird bei EPG-Streams durch den Sendungstitel ersetzt) nicht
   bemerken oder nicht stoert, ungefragt nichts aendern. Ueber die Setup-
   Option "Korrekten Sendernamen bei EPG-Streams anzeigen" bewusst
   aktivierbar. */
bool g_ServiceNameWorkaroundEnabled = false;

/* Same problem for eDebugImpl(int flags, const char*, ...), the actual logging
   function behind the eDebug()/eLog() macros: not exported by the real enigma2
   binary either, so provide my own implementation writing to /tmp/serviceapp.log
   via the same mechanism as SALOG. */
#include <cstdarg>
void eDebugImpl(int flags, const char *fmt, ...)
{
	(void)flags;
	FILE *_sf = fopen("/tmp/serviceapp.log", "a");
	if (!_sf)
		return;
	fprintf(_sf, "[serviceapp] ");
	va_list ap;
	va_start(ap, fmt);
	vfprintf(_sf, fmt, ap);
	va_end(ap);
	fprintf(_sf, "\n");
	fflush(_sf);
	fclose(_sf);
}

#define SALOG(fmt, ...) do { \
    if (g_debugLoggingEnabled) { \
        FILE *_sf = fopen("/tmp/serviceapp.log", "a"); \
        if (_sf) { fprintf(_sf, "[serviceapp] " fmt "\n", ##__VA_ARGS__); fflush(_sf); fclose(_sf); } \
    } \
} while(0)

__attribute__((constructor))
static void sa_so_loaded(void) {
    SALOG(".so LOADED");
}

enum
{
	SUBSERVICES_INDEX_START = 1,
	SUBSERVICES_INDEX_END = 0xFF,
	SUBSERVICES_BITRATEKB_START = 0x100
};

enum
{
	EXTEPLAYER3,
	GSTPLAYER,
};

enum
{
	OPTIONS_SERVICEMP3,
	OPTIONS_SERVICEGSTPLAYER,
	OPTIONS_SERVICEEXTEPLAYER3,
	OPTIONS_USER,
};

static int g_playerServiceMP3 = GSTPLAYER;
static bool g_useUserSettings = false;

static GstPlayerOptions g_GstPlayerOptionsServiceMP3;
static GstPlayerOptions g_GstPlayerOptionsServiceGst;
static GstPlayerOptions g_GstPlayerOptionsUser;

static ExtEplayer3Options g_ExtEplayer3OptionsServiceMP3;
static ExtEplayer3Options g_ExtEplayer3OptionsServiceExt3;
static ExtEplayer3Options g_ExtEplayer3OptionsUser;

int getServiceExt3HlsQualityMode()
{
	return g_ExtEplayer3OptionsServiceExt3.hlsQualityMode;
}

static eServiceAppOptions g_ServiceAppOptionsServiceMP3;
static eServiceAppOptions g_ServiceAppOptionsServiceExt3;
static eServiceAppOptions g_ServiceAppOptionsServiceGst;
static eServiceAppOptions g_ServiceAppOptionsUser;

static const std::string gReplaceServiceMP3Path = eEnv::resolve("$sysconfdir/enigma2/serviceapp_replaceservicemp3");
static const bool gReplaceServiceMP3 = ( access( gReplaceServiceMP3Path.c_str(), F_OK ) != -1 );

static pthread_mutex_t s_audio_cache_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool s_audio_cache_loaded = false;
static std::map<std::string, int> s_audio_cache_map;
static std::list<std::string> s_audio_cache_order;
static const size_t kMaxAudioCacheEntries = 500;

static std::string audioCacheFilePath()
{
	return eEnv::resolve("$sysconfdir/enigma2/serviceapp_audiocache");
}

static bool isCalledFromPythonFunc(const char *funcName, const char *fileSubstr)
{
	bool found = false;
	PyGILState_STATE gstate = PyGILState_Ensure();
	PyFrameObject *frame = PyEval_GetFrame();
	for (int depth = 0; frame && depth < 12; frame = frame->f_back, ++depth)
	{
		if (!frame->f_code)
			continue;
		PyObject *nameObj = frame->f_code->co_name;
		if (!nameObj || !PyString_Check(nameObj))
			continue;
		if (strcmp(PyString_AS_STRING(nameObj), funcName) != 0)
			continue;
		if (!fileSubstr)
		{
			found = true;
			break;
		}
		PyObject *fileObj = frame->f_code->co_filename;
		if (fileObj && PyString_Check(fileObj) && strstr(PyString_AS_STRING(fileObj), fileSubstr))
		{
			found = true;
			break;
		}
	}
	PyGILState_Release(gstate);
	return found;
}

static pts_t getEmcJumpMarginPts()
{
	pts_t margin = 108000000LL; /* EMC-Default: 20 Minuten */
	PyGILState_STATE gstate = PyGILState_Ensure();
	PyObject *mod = PyImport_ImportModule("Components.config");
	if (mod)
	{
		PyObject *cfg = PyObject_GetAttrString(mod, "config");
		PyObject *rec = cfg ? PyObject_GetAttrString(cfg, "recording") : NULL;
		PyObject *mb = rec ? PyObject_GetAttrString(rec, "margin_before") : NULL;
		PyObject *val = mb ? PyObject_GetAttrString(mb, "value") : NULL;
		if (val && (PyInt_Check(val) || PyLong_Check(val)))
		{
			long mins = PyLong_AsLong(val);
			if (mins > 0)
				margin = (pts_t)mins * 60LL * 90000LL * 2LL;
		}
		Py_XDECREF(val);
		Py_XDECREF(mb);
		Py_XDECREF(rec);
		Py_XDECREF(cfg);
		Py_DECREF(mod);
	}
	if (PyErr_Occurred())
		PyErr_Clear();
	PyGILState_Release(gstate);
	return margin;
}

static bool isAudioUseCacheEnabled()
{
	bool enabled = true;
	PyGILState_STATE gstate = PyGILState_Ensure();
	PyObject *mod = PyImport_ImportModule("Components.config");
	if (mod)
	{
		PyObject *cfg = PyObject_GetAttrString(mod, "config");
		PyObject *al = cfg ? PyObject_GetAttrString(cfg, "autolanguage") : NULL;
		PyObject *uc = al ? PyObject_GetAttrString(al, "audio_usecache") : NULL;
		PyObject *val = uc ? PyObject_GetAttrString(uc, "value") : NULL;
		if (val)
			enabled = (PyObject_IsTrue(val) == 1);
		Py_XDECREF(val);
		Py_XDECREF(uc);
		Py_XDECREF(al);
		Py_XDECREF(cfg);
		Py_DECREF(mod);
	}
	if (PyErr_Occurred())
		PyErr_Clear();
	PyGILState_Release(gstate);
	return enabled;
}

static void loadAudioTrackCacheLocked()
{
	if (s_audio_cache_loaded)
		return;
	s_audio_cache_loaded = true;
	std::ifstream f(audioCacheFilePath().c_str());
	if (!f.is_open())
		return;
	std::string line;
	while (std::getline(f, line))
	{
		size_t tab = line.find('\t');
		if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size())
			continue;
		int track = atoi(line.substr(0, tab).c_str());
		if (track < 0 || track > 255)
			continue;
		std::string key = line.substr(tab + 1);
		while (!key.empty() && (key[key.size() - 1] == '\r' || key[key.size() - 1] == '\n'))
			key.erase(key.size() - 1);
		if (key.empty())
			continue;
		if (s_audio_cache_map.find(key) == s_audio_cache_map.end())
		{
			if (s_audio_cache_order.size() >= kMaxAudioCacheEntries)
			{
				s_audio_cache_map.erase(s_audio_cache_order.front());
				s_audio_cache_order.pop_front();
			}
			s_audio_cache_order.push_back(key);
		}
		s_audio_cache_map[key] = track;
	}
}

static int lookupCachedAudioTrack(const std::string &key)
{
	if (key.empty())
		return -1;
	pthread_mutex_lock(&s_audio_cache_mutex);
	loadAudioTrackCacheLocked();
	std::map<std::string, int>::const_iterator it = s_audio_cache_map.find(key);
	int result = (it != s_audio_cache_map.end()) ? it->second : -1;
	pthread_mutex_unlock(&s_audio_cache_mutex);
	return result;
}

static void storeCachedAudioTrack(const std::string &key, int track)
{
	if (key.empty() || track < 0 || track > 255)
		return;
	pthread_mutex_lock(&s_audio_cache_mutex);
	loadAudioTrackCacheLocked();
	std::map<std::string, int>::iterator it = s_audio_cache_map.find(key);
	if (it != s_audio_cache_map.end() && it->second == track)
	{
		pthread_mutex_unlock(&s_audio_cache_mutex);
		return;
	}
	if (it != s_audio_cache_map.end())
		s_audio_cache_order.remove(key);
	else if (s_audio_cache_order.size() >= kMaxAudioCacheEntries)
	{
		s_audio_cache_map.erase(s_audio_cache_order.front());
		s_audio_cache_order.pop_front();
	}
	s_audio_cache_order.push_back(key);
	s_audio_cache_map[key] = track;

	std::string path = audioCacheFilePath();
	std::string tmp = path + ".tmp";
	FILE *fp = fopen(tmp.c_str(), "w");
	if (fp)
	{
		bool ok = true;
		for (std::list<std::string>::const_iterator lit = s_audio_cache_order.begin();
		     lit != s_audio_cache_order.end(); ++lit)
		{
			std::map<std::string, int>::const_iterator mit = s_audio_cache_map.find(*lit);
			if (mit != s_audio_cache_map.end())
			{
				if (fprintf(fp, "%d\t%s\n", mit->second, lit->c_str()) < 0)
					ok = false;
			}
		}
		if (fclose(fp) != 0)
			ok = false;
		if (ok)
			rename(tmp.c_str(), path.c_str());
		else
			unlink(tmp.c_str());
	}
	pthread_mutex_unlock(&s_audio_cache_mutex);
}

static std::string buildAudioCacheKey(const eServiceReference &ref)
{
	if (ref.path.find("://") == std::string::npos || ref.path.compare(0, 7, "file://") == 0)
		return "";
	std::string clean = Url(ref.path).url();
	std::string sanitized;
	sanitized.reserve(clean.size());
	for (size_t i = 0; i < clean.size(); i++)
	{
		unsigned char c = (unsigned char)clean[i];
		if (c != '\r' && c != '\n' && c != '\t')
			sanitized.push_back((char)c);
	}
	if (sanitized.empty())
		return "";
	std::ostringstream oss;
	oss << ref.type << ":" << sanitized;
	return oss.str();
}

// Workaround fuer einen VTi-eigenen Anzeigefehler (Components/Converter/ServiceName.py):
// VTi nimmt an, jeder Service mit gesetztem Pfad, fuer den die statische getEvent()-
// Abfrage ein EPG-Event liefert, muesse eine Aufnahme von der Festplatte sein, und
// ersetzt dann in Infobar/Display den Sendernamen durch den Sendungstitel. Seit dem
// eigenen EPG-Piggyback-Feature fuer Streams (eStaticServiceAppInfo::getEvent weiter
// unten) trifft das faelschlicherweise auch auf aktiv laufende 5002-Streams zu.
// s_active_services haelt die Referenzen aller aktuell aktiv spielenden eServiceApp-
// Instanzen; die statische "Jetzt"-Abfrage (start_time==-1) liefert fuer genau diese
// Referenzen kein Event, wodurch VTis Fehlannahme nicht mehr greift. Die eigentliche
// Live-Now/Next-Anzeige (eServiceApp::getEvent) sowie jede EPG-Abfrage fuer andere
// Kanaele oder mit einem konkreten Zeitpunkt (start_time>0, z.B. Timer-Pruefungen)
// bleiben davon unberuehrt.
static pthread_mutex_t s_active_services_mutex = PTHREAD_MUTEX_INITIALIZER;
static std::list<eServiceReference> s_active_services;

// Vergleicht zwei Referenzen anhand Typ, DVB-Feldern (sid/tsid/onid/namespace) und
// dekodiertem Pfad - ein reiner String-/operator==-Vergleich waere nicht robust
// genug, falls der Pfad an einer Stelle noch "%3a"-kodiert und an anderer bereits
// dekodiert vorliegt.
static bool activeServiceRefMatches(const eServiceReference &a, const eServiceReference &b)
{
	if (a.type != b.type)
		return false;
	if (memcmp(a.data, b.data, sizeof(int) * 8) != 0)
		return false;
	return Url(a.path).url() == Url(b.path).url();
}

static bool isM2TSService(const eServiceReference& ref)
{
	if (ref.type == eServiceFactoryApp::idServiceM2TS)
		return true;

	std::string p = ref.path;
	size_t sep = p.find_first_of("|?#");
	if (sep != std::string::npos)
		p = p.substr(0, sep);

	size_t dot = p.find_last_of('.');
	if (dot != std::string::npos)
	{
		std::string ext = p.substr(dot);
		if (strcasecmp(ext.c_str(), ".m2ts") == 0 || strcasecmp(ext.c_str(), ".mts") == 0)
			return true;
	}
	return false;
}

static BasePlayer *createPlayer(const eServiceReference& ref)
{
	BasePlayer *player = NULL;
	const bool isM2TS = isM2TSService(ref);

	if (ref.type == eServiceFactoryApp::idServiceExtEplayer3 || isM2TS || (ref.type == eServiceFactoryApp::idServiceMP3 && g_playerServiceMP3 == EXTEPLAYER3) )
	{
		ExtEplayer3Options *options = NULL;
		ExtEplayer3Options localOptions;

		if (g_useUserSettings)
			options = &g_ExtEplayer3OptionsUser;
		else if (ref.type == eServiceFactoryApp::idServiceExtEplayer3 || isM2TS)
		{
			localOptions = g_ExtEplayer3OptionsServiceExt3;
			if (isM2TS && (g_ExtEplayer3OptionsServiceMP3.downmix || g_ExtEplayer3OptionsServiceExt3.downmix))
			{
				localOptions.downmix = true;
			}
			options = &localOptions;
		}
		else
			options = &g_ExtEplayer3OptionsServiceMP3;
		player = new ExtEplayer3(*options);
	}
	else if (ref.type == eServiceFactoryApp::idServiceGstPlayer || (ref.type == eServiceFactoryApp::idServiceMP3 && g_playerServiceMP3 == GSTPLAYER) )
	{
		GstPlayerOptions *options = NULL;
		if (g_useUserSettings)
			options = &g_GstPlayerOptionsUser;
		else if (ref.type == eServiceFactoryApp::idServiceGstPlayer)
			options = &g_GstPlayerOptionsServiceGst;
		else
			options = &g_GstPlayerOptionsServiceMP3;
		player = new GstPlayer(*options);
	}
	return player;
}

static eServiceAppOptions *createOptions(const eServiceReference& ref)
{
	const bool isM2TS = isM2TSService(ref);
	eServiceAppOptions *options = NULL;

	if (isM2TS || ref.type == eServiceFactoryApp::idServiceExtEplayer3)
	{
		options = &g_ServiceAppOptionsServiceExt3;
	}
	else
	{
		switch(ref.type)
		{
			case eServiceFactoryApp::idServiceMP3:
				options = &g_ServiceAppOptionsServiceMP3;
				break;
			case eServiceFactoryApp::idServiceGstPlayer:
				options = &g_ServiceAppOptionsServiceGst;
				break;
			default:
				options = &g_ServiceAppOptionsServiceMP3;
				break;
		}
	}
	if(g_useUserSettings)
	{
		options = &g_ServiceAppOptionsUser;
	}
	return new eServiceAppOptions(*options);
}


class eServiceOfflineOperations: public iServiceOfflineOperations
{
	DECLARE_REF(eServiceOfflineOperations);
	eServiceReference m_ref;
public:
	eServiceOfflineOperations(const eServiceReference &ref);

	RESULT deleteFromDisk(int simulate);
	RESULT getListOfFilenames(std::list<std::string> &);
	RESULT reindex();
};

DEFINE_REF(eServiceOfflineOperations);

eServiceOfflineOperations::eServiceOfflineOperations(const eServiceReference &ref): m_ref((const eServiceReference&)ref)
{
}

RESULT eServiceOfflineOperations::deleteFromDisk(int simulate)
{
	if (!simulate)
	{
		std::list<std::string> res;
		if (getListOfFilenames(res))
			return -1;

		eBackgroundFileEraser *eraser = eBackgroundFileEraser::getInstance();
		if (!eraser)
			eDebug("[eServiceOfflineOperations] FATAL !! can't get background file eraser");

		for (std::list<std::string>::iterator i(res.begin()); i != res.end(); ++i)
		{
			eDebug("[eServiceOfflineOperations] Removing %s...", i->c_str());
			if (eraser)
				eraser->erase(i->c_str());
			else
				::unlink(i->c_str());
		}
	}
	return 0;
}

RESULT eServiceOfflineOperations::getListOfFilenames(std::list<std::string> &res)
{
	res.clear();
	res.push_back(m_ref.path);
	return 0;
}

RESULT eServiceOfflineOperations::reindex()
{
	return -1;
}


RESULT eServiceFactoryApp::play(const eServiceReference &ref, ePtr<iPlayableService> &ptr)
{
	SALOG("play() called type=%d path=%s", ref.type, redactUrlForLog(ref.path).c_str());
	ptr = new eServiceApp(ref);
	SALOG("play() done ptr=%p", (void*)ptr.operator->());
	return 0;
}

RESULT eServiceFactoryApp::record(const eServiceReference &ref, ePtr<iRecordableService> &ptr)
{
	SALOG("record() called type=%d path=%s", ref.type, redactUrlForLog(ref.path).c_str());
	// Jeder Aufruf bekommt ein eigenes Objekt, wie bei eDVBServiceRecord. VTis
	// TimerSanityCheck holt sich bei jedem neuen Timer fuer alle anstehenden
	// Timer simulierte Aufnahmen, und eNavigation::stopRecordService() ruft auf
	// jeder davon stop() auf. Ein pro Referenz geteiltes Objekt wuerde dabei
	// die echte, laufende Aufnahme beenden. Simulationen lassen sich hier nicht
	// erkennen: record() erfaehrt nichts davon, und bei http/rtsp ueberspringt
	// VTi das start(true).
	ptr = new eServiceAppRecord(ref);
	return 0;
}

RESULT eServiceFactoryApp::offlineOperations(const eServiceReference &ref, ePtr<iServiceOfflineOperations> &ptr)
{
	ptr = new eServiceOfflineOperations(ref);
	return 0;
}


void eServiceApp::AddRef()
{
	++ref;
}
void eServiceApp::Release()
{
	int r = --ref;
	if (!r) delete this;
}

eServiceApp::eServiceApp(eServiceReference ref):
	m_ref(ref),
	m_subservices_checked(false),
	player(0),
	extplayer(0),
	m_paused(false),
	m_framerate(-1),
	m_width(-1),
	m_height(-1),
	m_progressive(-1),
	m_subtitle_pages(0),
	m_has_selected_subtitle_track(false),
	m_prev_subtitle_message(0),
	m_prev_subtitle_fps(1),
	m_prev_decoder_time(-1),
	m_decoder_time_valid_state(0),
	m_graphic_shown(false),
	m_pango_shown(false),
	m_graphic_start_ms(0),
	m_graphic_end_ms(0),
	m_graphic_shown_at(0),
	m_forced_only_pid(-1),
	m_forced_only_active(false),
	my_subtitle_sync_timer(0),
	my_event_updated_info_timer(0),
	my_live_reconnect_timer(0),
	my_live_check_timer(0)
#ifdef HAVE_EPG
	, my_nownext_timer(0),
	m_event_now_raw(0),
	m_event_next_raw(0)
#endif
	, m_stopping(false),
	m_player_started(false),
	m_player_start_time(0),
	m_live_reconnects(0),
	m_clean_ends(0),
	m_last_clean_end_ms(-1),
	m_ffmpeg_reconnect(true),
	m_not_live(false),
	m_reconnected(false),
	m_reconnect_subtitle(false),
	m_reconnect_audio_track(-1),
	m_reconnect_channel(STEREO),
	m_cached_audio_track(-1),
	m_max_position(0),
	m_cuesheet_changed(false),
	m_cutlist_enabled(0)
{
	SALOG("eServiceApp ctor: start path=%s", redactUrlForLog(ref.path).c_str());
	if (!isLocalFile())
	{
		m_audio_cache_key = buildAudioCacheKey(m_ref);
		if (!m_audio_cache_key.empty() && isAudioUseCacheEnabled()
				&& !getHeaders(m_ref.path).count("sapp_audio_id"))
		{
			m_cached_audio_track = lookupCachedAudioTrack(m_audio_cache_key);
			if (m_cached_audio_track >= 0)
				SALOG("audio cache: loaded track %d for %s", m_cached_audio_track, m_audio_cache_key.c_str());
		}
	}
	SALOG("eServiceApp ctor: sizeof(time_t)=%zu sizeof(timespec)=%zu", sizeof(time_t), sizeof(timespec));
	SALOG("eServiceApp ctor: sizeof(eServiceReference)=%zu offsetof_path=%zu", sizeof(eServiceReference), (size_t)&(((eServiceReference*)0)->path));
	options = createOptions(ref);
	SALOG("eServiceApp ctor: options created");
	extplayer = createPlayer(ref);
	SALOG("eServiceApp ctor: extplayer created");
	player = new PlayerBackend(extplayer);
	SALOG("eServiceApp ctor: PlayerBackend created");

	m_subtitle_widget = 0;
	SALOG("ctor: eApp=%p sizeof_eTimer=%zu", (void*)eApp, sizeof(eTimer));
	my_subtitle_sync_timer = eTimer::create(eApp);
	initTimerMutex(my_subtitle_sync_timer);
	my_subtitle_sync_timer->AddRef();
	SALOG("ctor: my_subtitle_sync_timer OK");
	my_subtitle_sync_timer->timeout.connect(
		SigC::bind(SigC::slot(&eServiceApp::s_pushSubtitles), this));
	SALOG("ctor: my_subtitle_sync_timer connected");

	SALOG("ctor: before my_event_updated_info_timer create");
	my_event_updated_info_timer = eTimer::create(eApp);
	SALOG("ctor: after my_event_updated_info_timer create=%p", (void*)my_event_updated_info_timer);
	initTimerMutex(my_event_updated_info_timer);
	my_event_updated_info_timer->AddRef();
	SALOG("ctor: after my_event_updated_info_timer AddRef");
	my_event_updated_info_timer->timeout.connect(
		SigC::bind(SigC::slot(&eServiceApp::s_signalEventUpdatedInfo), this));
	SALOG("ctor: my_event_updated_info_timer connected");

	my_live_reconnect_timer = eTimer::create(eApp);
	initTimerMutex(my_live_reconnect_timer);
	my_live_reconnect_timer->AddRef();
	my_live_reconnect_timer->timeout.connect(
		SigC::bind(SigC::slot(&eServiceApp::s_liveReconnect), this));

	my_live_check_timer = eTimer::create(eApp);
	initTimerMutex(my_live_check_timer);
	my_live_check_timer->AddRef();
	my_live_check_timer->timeout.connect(
		SigC::bind(SigC::slot(&eServiceApp::s_checkLiveRestart), this));

#ifdef HAVE_EPG
	my_nownext_timer = eTimer::create(eApp);
	initTimerMutex(my_nownext_timer);
	my_nownext_timer->AddRef();
	my_nownext_timer->timeout.connect(
		SigC::bind(SigC::slot(&eServiceApp::s_updateEpgCacheNowNext), this));
#endif
	SALOG("ctor: before gotPlayerMessage connect");
	player->gotPlayerMessage = [this](int msg) { gotExtPlayerMessage(msg); };
	m_has_event_slot = false;

	pthread_mutex_lock(&s_active_services_mutex);
	s_active_services.push_back(m_ref);
	pthread_mutex_unlock(&s_active_services_mutex);

	SALOG("ctor: DONE");
};

eServiceApp::~eServiceApp()
{
	SALOG("~eServiceApp: start");
	m_stopping = true;
	if (my_live_reconnect_timer) {
		my_live_reconnect_timer->stop();
		my_live_reconnect_timer->Release();
		my_live_reconnect_timer = 0;
	}
	if (my_live_check_timer) {
		my_live_check_timer->stop();
		my_live_check_timer->Release();
		my_live_check_timer = 0;
	}
	delete options;
	SALOG("~eServiceApp: options deleted");
	delete player;
	SALOG("~eServiceApp: player deleted");
	delete extplayer;
	SALOG("~eServiceApp: extplayer deleted");

	if (my_subtitle_sync_timer) {
		my_subtitle_sync_timer->stop();
		my_subtitle_sync_timer->Release();
		my_subtitle_sync_timer = 0;
	}
	if (my_event_updated_info_timer) {
		my_event_updated_info_timer->stop();
		my_event_updated_info_timer->Release();
		my_event_updated_info_timer = 0;
	}
	SALOG("~eServiceApp: timers destroyed");

	if (m_subtitle_widget) m_subtitle_widget->destroy();
	m_subtitle_widget = 0;
#ifdef HAVE_EPG
	if (my_nownext_timer) {
		my_nownext_timer->stop();
		my_nownext_timer->Release();
		my_nownext_timer = 0;
	}
	if (m_event_now_raw) {
		delete m_event_now_raw;
		m_event_now_raw = 0;
	}
	if (m_event_next_raw) {
		delete m_event_next_raw;
		m_event_next_raw = 0;
	}
#endif
	g_useUserSettings = false;

	pthread_mutex_lock(&s_active_services_mutex);
	for (std::list<eServiceReference>::iterator it = s_active_services.begin(); it != s_active_services.end(); ++it)
	{
		if (activeServiceRefMatches(*it, m_ref))
		{
			s_active_services.erase(it);
			break;
		}
	}
	pthread_mutex_unlock(&s_active_services_mutex);

	SALOG("~eServiceApp: done");
};



void eServiceApp::fillSubservices()
{
	m_subservice_vec.clear();
	m_subserviceref_vec.clear();

        if (isM3U8Url(m_ref.path))
	{
		M3U8VariantsExplorer ve(m_ref.path, filterHttpHeaders(getHeaders(m_ref.path)));
		m_subservice_vec = ve.getStreams(options->HLSAudioFilter);
		if (m_subservice_vec.empty())
		{
			eDebug("eServiceApp::fillSubservices - failed to retrieve subservices");
		}
		else
		{
			// sort subservices from best quality to worst (internally sorted according to bitrate)
			sort(m_subservice_vec.rbegin(), m_subservice_vec.rend());

			std::vector<M3U8StreamInfo>::const_iterator it;
			// find title from parent, if parent has already bitrate
			// string set, we look for this bitrate and separate original
			// name from it.
			std::string original_title(m_ref.name);
			for (it = m_subservice_vec.begin(); it != m_subservice_vec.end(); it++)
			{
				char bitrate_buf[32];
				snprintf(bitrate_buf, sizeof(bitrate_buf), "%lu", it->bitrate);
				std::string bitrate_str(bitrate_buf);
				size_t bitrate_idx = m_ref.name.find(": " + bitrate_str);
				if (bitrate_idx != std::string::npos)
				{
					original_title = m_ref.name.substr(0, bitrate_idx);
					break;
				}
			}

			int i = 0;
			for (it = m_subservice_vec.begin(); it != m_subservice_vec.end(); it++, i++)
			{
				if (SUBSERVICES_INDEX_START + i > SUBSERVICES_INDEX_END)
				{
					eWarning("eServiceApp::fillSubservices - cannot add more then %d subservices!", SUBSERVICES_INDEX_END);
					break;
				}
				// we need to copy all flags from parent service, neccessary for EPG
				eServiceReference ref(m_ref);
				// set index so we know which service to select from master playlist
				ref.setUnsignedData(7, SUBSERVICES_INDEX_START + i);
				// set parentTransportStreamId, since InfoBarSubservicesSupport
				// checks this flag when creating subservices menu. If it's available
				// at least for one subservice then it will allow to add subservices 
				// to bouquet or favorites, see subserviceSelection.
				//
				// If it's not available it will only allow to quickzap subservices and it
				// will also remove name for subservice service, see playSubservice.
				// eServiceReferenceDVB hat ein 'flags2'-Feld das eServiceReference
				// nicht besitzt — der Cast würde 4 Bytes hinter ref schreiben
				// und den Stack korrumpieren (Commit 4d3391f, echter Absturz).
				//
				// Bewusster, noch nicht behobener Funktionsverzicht: Der Fix hat
				// das Setzen von ParentServiceID/ParentTransportStreamID komplett
				// entfernt statt es sicher (z.B. über ein eigenes, richtig
				// dimensioniertes eServiceReferenceDVB-Objekt statt eines Casts
				// auf ref) wiederherzustellen. Laut Kommentar oben heisst das:
				// HLS-Subservices (Bitraten-Varianten) lassen sich seitdem nur
				// noch quickzappen, nicht mehr dauerhaft als eigener Favorit/
				// Bouquet-Eintrag speichern. Quickzap selbst ist unveraendert
				// funktionsfaehig. TODO: bei Gelegenheit sicher wiederherstellen.
				char bitrate_buf2[32];
				snprintf(bitrate_buf2, sizeof(bitrate_buf2), "%lu", it->bitrate);
				ref.name = original_title + ": " + bitrate_buf2 + "b/s";
				if (!it->resolution.empty())
					ref.name += " - " + it->resolution;
				m_subserviceref_vec.push_back(ref);
			}
			eDebug("eServiceApp::fillSubservices - found %zd subservices", m_subservice_vec.size());
		}
	}
	else
	{
		eDebug("eServiceApp::fillSubservices - failed to retrieve subservices, not supported url");
	}
}

#ifdef HAVE_EPG
void eServiceApp::updateEpgCacheNowNext()
{
	ePtr<iPlayableService> guard = this;
	bool update = false;
	Event *ptr_now = 0;
	Event *ptr_next = 0;
	eServiceReference ref;
	ref.flags = m_ref.flags;
	for (int i = 0; i < 8; ++i)
	{
		ref.data[i] = m_ref.getData(i);
	}

	if (eEPGCache::getInstance())
	{
		ref.type = m_ref.getData(0);
		if (ref.type > 0)
		{
			eEPGCache::getInstance()->lookupEventTime(ref, -1, ptr_now, 0);
			eEPGCache::getInstance()->lookupEventTime(ref, -1, ptr_next, 1);
		}
		else
		{
			ref.type = eServiceFactoryApp::idServiceMP3; // 4097
			eEPGCache::getInstance()->lookupEventTime(ref, -1, ptr_now, 0);
			eEPGCache::getInstance()->lookupEventTime(ref, -1, ptr_next, 1);
		}
	}

	if (m_event_now_raw != ptr_now || m_event_next_raw != ptr_next)
	{
		if (m_event_now_raw) delete m_event_now_raw;
		if (m_event_next_raw) delete m_event_next_raw;
		m_event_now_raw = ptr_now;
		m_event_next_raw = ptr_next;
		update = true;
	}
	else
	{
		if (ptr_now) delete ptr_now;
		if (ptr_next) delete ptr_next;
	}

	my_nownext_timer->start(60 * 1000, true); // Refresh every 60 seconds
	if (update)
	{
		if (m_has_event_slot) m_event_slot((iPlayableService*)this, evUpdatedEventInfo);
	}
}
#endif

ssize_t eServiceApp::getTrackPosition(const SubtitleTrack &track)
{
	ssize_t track_pos = -1;
	std::vector<SubtitleTrack>::const_iterator it(m_subtitle_tracks.begin());
	for (size_t i = 0; it != m_subtitle_tracks.end(); it++,i++)
	{
		if (it->pid == track.pid
				&& it->type == track.type
				&& it->page_number == track.page_number
				&& it->magazine_number == track.magazine_number)
		{
			track_pos = i;
			break;
		}
	}
	return track_pos;
}

void eServiceApp::addEmbeddedTrack(std::vector<struct SubtitleTrack> &subtitlelist, subtitleStream &s, int pid)
{
	m_subtitle_streams.push_back(s);
	struct SubtitleTrack track;
	track.type = 2;
	track.page_number = 1;
	track.magazine_number = 0;
	track.pid = pid;
	track.language_code = s.language_code;

	subtitlelist.push_back(track);
	m_subtitle_tracks.push_back(track);
}

void eServiceApp::addExternalTrack(std::vector<struct SubtitleTrack> &subtitlelist, int pid, std::string lang, std::string path)
{
	subtitleStream s;
	s.path = path;
	m_subtitle_streams.push_back(s);

	struct SubtitleTrack track;
	track.type = 2;
	track.page_number = 4;
	track.magazine_number = 0;
	track.pid = pid;
	track.language_code = lang;

	subtitlelist.push_back(track);
	m_subtitle_tracks.push_back(track);
}

bool eServiceApp::isEmbeddedTrack(const SubtitleTrack &track)
{
	return (track.type == 2 && track.page_number == 1);
}

bool eServiceApp::isExternalTrack(const SubtitleTrack &track)
{
	return (track.type == 2 && track.page_number == 4);
}

static void removeSubtitleFiles(const subtitleMessage &sub, const std::set<std::string> *keep = NULL)
{
	for (size_t i = 0; i < sub.images.size(); i++)
	{
		if (keep && keep->count(sub.images[i].file))
			continue;
		unlink(sub.images[i].file.c_str());
	}
}

static int64_t monotonicMs()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void eServiceApp::pullSubtitles()
{
	std::queue<subtitleMessage> pulled;
	player->getSubtitles(pulled);
	eDebug("eServiceApp::pullSubtitles - pulling %d subtitles", (int)pulled.size());
	addSubtitles(pulled);
	my_subtitle_sync_timer->start(1, true);
}

void eServiceApp::addSubtitles(std::queue<subtitleMessage> &pulled)
{
	while (!pulled.empty())
	{
		subtitleMessage sub = pulled.front();
		if (sub.graphic)
			addGraphicSubtitle(sub);
		else
			m_embedded_subtitle_pages.insert(subtitle_pages_map_pair(sub.end_ms, sub));
		pulled.pop();
	}
}

void eServiceApp::addGraphicSubtitle(const subtitleMessage &sub)
{
	std::set<std::string> files;
	for (size_t i = 0; i < sub.images.size(); i++)
		files.insert(sub.images[i].file);

	std::vector<subtitleMessage> cut;
	std::vector<bool> cut_shown;
	for (subtitle_pages_map::iterator it = m_embedded_subtitle_pages.begin(); it != m_embedded_subtitle_pages.end();)
	{
		const subtitleMessage &m = it->second;
		if (!m.graphic || m.start_ms > sub.start_ms || m.end_ms <= sub.start_ms)
		{
			++it;
			continue;
		}
		bool shown = (m_prev_subtitle_message == &m);
		if (m.start_ms == sub.start_ms)
		{
			removeSubtitleFiles(m, &files);
			if (shown)
				m_prev_subtitle_message = NULL;
		}
		else
		{
			subtitleMessage c = m;
			c.end_ms = sub.start_ms;
			c.duration_ms = c.end_ms - c.start_ms;
			cut.push_back(c);
			cut_shown.push_back(shown);
		}
		m_embedded_subtitle_pages.erase(it++);
	}
	for (size_t k = 0; k < cut.size(); k++)
	{
		std::pair<subtitle_pages_map::iterator, bool> r = m_embedded_subtitle_pages.insert(subtitle_pages_map_pair(cut[k].end_ms, cut[k]));
		if (!r.second)
		{
			std::set<std::string> keep(files);
			for (size_t i = 0; i < r.first->second.images.size(); i++)
				keep.insert(r.first->second.images[i].file);
			removeSubtitleFiles(cut[k], &keep);
			if (cut_shown[k])
				m_prev_subtitle_message = NULL;
		}
		else if (cut_shown[k])
		{
			m_prev_subtitle_message = &(r.first->second);
		}
	}

	if (m_graphic_shown && m_graphic_start_ms <= sub.start_ms && m_graphic_end_ms > sub.start_ms)
		m_graphic_end_ms = sub.start_ms;
	if (sub.images.empty())
		return;

	subtitleMessage page = sub;
	for (subtitle_pages_map::const_iterator it = m_embedded_subtitle_pages.begin(); it != m_embedded_subtitle_pages.end(); ++it)
		if (it->second.graphic && it->second.start_ms > page.start_ms && it->second.start_ms < page.end_ms)
			page.end_ms = it->second.start_ms;
	page.duration_ms = page.end_ms - page.start_ms;
	if (!m_embedded_subtitle_pages.insert(subtitle_pages_map_pair(page.end_ms, page)).second)
	{
		std::set<std::string> keep;
		subtitle_pages_map::const_iterator other = m_embedded_subtitle_pages.find(page.end_ms);
		for (size_t i = 0; i < other->second.images.size(); i++)
			keep.insert(other->second.images[i].file);
		removeSubtitleFiles(page, &keep);
	}
}

void eServiceApp::removePastGraphicSubtitles(int32_t decoder_ms)
{
	if (decoder_ms <= 0)
		return;
	subtitle_pages_map::iterator end = m_embedded_subtitle_pages.lower_bound((uint32_t)decoder_ms);
	for (subtitle_pages_map::iterator it = m_embedded_subtitle_pages.begin(); it != end;)
	{
		if (!it->second.graphic)
		{
			++it;
			continue;
		}
		removeSubtitleFiles(it->second);
		if (m_prev_subtitle_message == &(it->second))
			m_prev_subtitle_message = NULL;
		m_embedded_subtitle_pages.erase(it++);
	}
}

void eServiceApp::showGraphicSubtitle(const subtitleMessage &sub)
{
	if (!m_subtitle_widget)
		return;
	eDVBSubtitlePage page;
	page.m_show_time = (pts_t)sub.start_ms * 90;
	page.m_display_size = eSize(EXT3_GRAPHIC_SUB_WIDTH, EXT3_GRAPHIC_SUB_HEIGHT);
	for (size_t i = 0; i < sub.images.size(); i++)
	{
		ePtr<gPixmap> pixmap;
		loadPNG(pixmap, sub.images[i].file.c_str(), 0);
		if (!pixmap)
		{
			eWarning("eServiceApp::showGraphicSubtitle - cannot load %s", sub.images[i].file.c_str());
			continue;
		}
		eDVBSubtitleRegion region;
		region.m_pixmap = pixmap;
		region.m_position = ePoint(sub.images[i].x, sub.images[i].y);
		page.m_regions.push_back(region);
	}
	m_graphic_page = page;
	m_subtitle_widget->setPage(m_graphic_page);
	m_graphic_shown = true;
	m_graphic_start_ms = sub.start_ms;
	m_graphic_end_ms = sub.end_ms;
	m_graphic_shown_at = monotonicMs();
}

void eServiceApp::hideGraphicSubtitle()
{
	if (m_graphic_shown && m_subtitle_widget)
	{
		eDVBSubtitlePage page;
		page.m_show_time = 0;
		page.m_display_size = eSize(EXT3_GRAPHIC_SUB_WIDTH, EXT3_GRAPHIC_SUB_HEIGHT);
		m_subtitle_widget->setPage(page);
	}
	m_graphic_shown = false;
	m_graphic_page = eDVBSubtitlePage();
}

void eServiceApp::hideTextSubtitle()
{
	if (m_pango_shown && m_subtitle_widget)
	{
		ePangoSubtitlePage page;
		page.m_show_pts = 0;
		page.m_timeout = 1;
		m_subtitle_widget->setPage(page);
	}
	m_pango_shown = false;
}

void eServiceApp::discardQueuedSubtitles()
{
	std::queue<subtitleMessage> pulled;
	player->getSubtitles(pulled);
	for (; !pulled.empty(); pulled.pop())
		if (pulled.front().graphic)
			removeSubtitleFiles(pulled.front(), NULL);
}

void eServiceApp::updateGraphicSubtitle(int32_t decoder_ms, int32_t &next_timer)
{
	if (!m_graphic_shown)
		return;
	if (!m_subtitle_widget || decoder_ms > (int32_t)m_graphic_end_ms)
	{
		hideGraphicSubtitle();
		return;
	}
	int64_t now = monotonicMs();
	if (now - m_graphic_shown_at >= 5000)
	{
		m_subtitle_widget->setPage(m_graphic_page);
		m_graphic_shown_at = now;
	}
	int32_t wait = (int32_t)(m_graphic_shown_at + 5000 - now);
	if (!m_paused)
		wait = std::min((int32_t)m_graphic_end_ms - decoder_ms + 1, wait);
	if (wait < 10)
		wait = 10;
	if (next_timer == 0 || wait < next_timer)
		next_timer = wait;
}

void eServiceApp::clearEmbeddedSubtitlePages(bool hide, const std::set<std::string> *keep)
{
	for (subtitle_pages_map::const_iterator it = m_embedded_subtitle_pages.begin(); it != m_embedded_subtitle_pages.end(); ++it)
		if (it->second.graphic)
			removeSubtitleFiles(it->second, keep);
	m_embedded_subtitle_pages.clear();
	m_prev_subtitle_message = NULL;
	if (!hide)
	{
		m_graphic_shown = false;
		m_pango_shown = false;
	}
	hideGraphicSubtitle();
	hideTextSubtitle();
}

void eServiceApp::pushSubtitles()
{
	pts_t running_pts = 0;
	int32_t next_timer = 0, decoder_ms = 0, start_ms, end_ms, diff_start_ms, diff_end_ms;
	bool clock_ok = false;
	subtitle_pages_map::const_iterator current;

	int delay = eConfigManager::getConfigIntValue("config.subtitles.pango_subtitles_delay");
	if (m_has_selected_subtitle_track && isExternalTrack(m_selected_subtitle_track))
	{
		int subtitle_fps = eConfigManager::getConfigIntValue("config.subtitles.pango_subtitles_fps");
		if (subtitle_fps != m_prev_subtitle_fps)
		{
			m_prev_subtitle_fps = subtitle_fps;
			ssize_t track_pos = getTrackPosition(m_selected_subtitle_track);
			const subtitleMap *submap = NULL;
			if (track_pos != -1)
			submap = m_subtitle_manager.load(m_subtitle_streams[track_pos].path, m_framerate, subtitle_fps);
			if (submap)
			{
				m_prev_subtitle_message = NULL;
				m_subtitle_pages = submap;
			}
		}
	}

	if (!m_subtitle_pages)
		return;

	if (getPlayPosition(running_pts) < 0)
	{
		m_decoder_time_valid_state = 0;
		next_timer = 50;
		goto exit;
	}
	if (m_decoder_time_valid_state < 3)
	{
		m_decoder_time_valid_state++;
		// this happens after we start seeking operation
		// decoder pts is not updated, we have to wait
		// for seek to finish.
		if (m_prev_decoder_time == running_pts)
		{
			m_decoder_time_valid_state = 0;
		}
		if (m_decoder_time_valid_state < 3)
		{
			// eDebug("eServiceApp::pushSubtitles - waiting for clock to stabilise: valid=%d, prev=%lld,current=%lld",
			//		m_decoder_time_valid_state, m_prev_decoder_time, decoder_ms);
			m_prev_decoder_time = running_pts;
			// we are updating play position every 100ms in extplayer
			// so to see any progress in decoder_ms we have to wait a little longer
			next_timer = 110;
			goto exit;
		}
		// eDebug("eServiceApp::pushSubtitles - push subtitles, clock stable");
	}
	decoder_ms = (running_pts - delay) / 90;
	clock_ok = true;
	if (m_subtitle_pages == &m_embedded_subtitle_pages)
		removePastGraphicSubtitles(decoder_ms);

	for (current = m_subtitle_pages->lower_bound(decoder_ms); current != m_subtitle_pages->end(); current++)
	{
		start_ms = current->second.start_ms;
		end_ms = current->second.end_ms;
		diff_start_ms = start_ms - decoder_ms;
		diff_end_ms = end_ms - decoder_ms;
		
		//eDebug("eServiceApp::pushSubtitles - next subtitle: decoder: %d, start: %d, end: %d, duration_ms: %d, diff_start: %d, diff_end: %d : %s",
		//	decoder_ms, start_ms, end_ms, end_ms - start_ms, diff_start_ms, diff_end_ms, current->second.text.c_str());

		if (diff_end_ms < 0)
		{
			//eDebug("eServiceApp::pushSubtitles - current sub has already ended, skip: %d", diff_end_ms);
			continue;
		}
		if (diff_start_ms > 50)
		{
			//eDebug("eServiceApp::pushSubtitles - current sub in the future, start timer, %d", diff_start_ms);
			next_timer = diff_start_ms;
			goto exit;
		}
		// don't show the same message twice
		if (m_prev_subtitle_message && m_prev_subtitle_message == &(current->second))
		{
			next_timer = 30;
			goto exit;
		}
		if (m_subtitle_widget && !m_paused && current->second.graphic)
		{
			m_prev_subtitle_message = &(current->second);
			showGraphicSubtitle(current->second);
		}
		else if (m_subtitle_widget && !m_paused)
		{
			//eDebug("eServiceApp::pushSubtitles - current sub actual, show!");
			m_prev_subtitle_message = &(current->second);
			ePangoSubtitlePage pango_page;
			gRGB rgbcol(0xD0,0xD0,0xD0);

			pango_page.m_elements.push_back(ePangoSubtitlePageElement(rgbcol, current->second.text.c_str()));
			pango_page.m_show_pts = start_ms * 90; // actually completely unused by widget!
			pango_page.m_timeout = end_ms - decoder_ms; // take late start into account

			m_subtitle_widget->setPage(pango_page);
			m_pango_shown = true;
		}
		//eDebug("eServiceApp::pushSubtitles - no next sub scheduled, check NEXT subtitle");
	}
exit:
	if (clock_ok)
		updateGraphicSubtitle(decoder_ms, next_timer);
	if (next_timer == 0)
	{
		//eDebug("eServiceApp::pushSubtitles - next timer = 0, set default timer!");
		next_timer = 1000;
	}
	my_subtitle_sync_timer->start(next_timer, true);
}

void eServiceApp::signalEventUpdatedInfo()
{
	ePtr<iPlayableService> guard = this;
	eDebug("eServiceApp::signalEventUpdatedInfo");
	if (m_has_event_slot) m_event_slot(this, evUpdatedInfo);
}

void eServiceApp::gotExtPlayerMessage(int message)
{
	ePtr<iPlayableService> guard = this;
	switch (message)
	{
		case PlayerMessage::start:
			eDebug("eServiceApp::gotExtPlayerMessage - start");
			m_player_started = true;
			m_player_start_time = ::time(0);
			{
				/* Laenge aktiv anfordern, damit isLiveStream() nicht davon abhaengt,
				 * ob die Oberflaeche getLength() aufruft. */
				int length_ms = 0;
				player->getLength(length_ms);
			}
			if (m_reconnected)
			{
				m_reconnected = false;
				if (m_reconnect_channel != STEREO)
				{
					int ch = m_reconnect_channel;
					m_reconnect_channel = STEREO;
					player->audioSelectChannel(ch);
				}
				if (m_has_selected_subtitle_track && isExternalTrack(m_selected_subtitle_track) && m_subtitle_pages)
				{
					my_subtitle_sync_timer->start(1, true);
				}
			}
			if (m_has_event_slot) m_event_slot(this, evUpdatedEventInfo);
			if (m_has_event_slot) m_event_slot(this, evStart);
			my_event_updated_info_timer->start(1000, true);
#ifdef HAVE_EPG
			updateEpgCacheNowNext();
#endif
			break;
		case PlayerMessage::stop:
			eDebug("eServiceApp::gotExtPlayerMessage - stop");
			if (my_live_check_timer)
				my_live_check_timer->stop();
			if (m_not_live)
			{
				if (m_has_event_slot) m_event_slot(this, evEOF);
				break;
			}
			if (!m_stopping && isLiveStream() && !isPermanentPlayerError())
			{
				static const int kReconnectDelaysSec[] = { 3, 5, 10, 20, 30, 30, 30, 30, 30, 30 };
				static const int kMaxReconnects = sizeof(kReconnectDelaysSec) / sizeof(kReconnectDelaysSec[0]);

				time_t played_sec = m_player_started ? (::time(0) - m_player_start_time) : 0;
				if (played_sec >= 600)
				{
					m_clean_ends = 0;
					m_last_clean_end_ms = -1;
				}
				if (played_sec >= 30)
				{
					m_live_reconnects = 0;
				}
				errorMessage err;
				bool is_clean_end = m_player_started && (player->exitCode() == 0) && (player->getErrorMessage(err) != 0);
				if (is_clean_end)
				{
					m_ffmpeg_reconnect = false;
					int end_ms = -1;
					if (player->getPlayPosition(end_ms) < 0)
						end_ms = -1;
					if (end_ms >= 30000 && m_last_clean_end_ms >= 0 && abs(end_ms - m_last_clean_end_ms) <= 3000)
					{
						SALOG("live reconnect: ended cleanly at %d s again (VOD without length), giving up", end_ms / 1000);
						if (m_has_event_slot) m_event_slot(this, evEOF);
						break;
					}
					m_last_clean_end_ms = end_ms;
					if (++m_clean_ends > 3)
					{
						SALOG("live reconnect: ended cleanly %d times (VOD without length), giving up", m_clean_ends);
						if (m_has_event_slot) m_event_slot(this, evEOF);
						break;
					}
				}
				if (m_live_reconnects < kMaxReconnects)
				{
					int delay_sec = kReconnectDelaysSec[m_live_reconnects];
					m_live_reconnects++;
					SALOG("live reconnect: scheduling attempt %d/%d in %d s", m_live_reconnects, kMaxReconnects, delay_sec);
					my_live_reconnect_timer->start(delay_sec * 1000, true);
					break;
				}
				SALOG("live reconnect: giving up after %d attempts", kMaxReconnects);
			}
			if (m_has_event_slot) m_event_slot(this, evEOF);
			break;
		case PlayerMessage::pause:
			eDebug("eServiceApp::gotExtPlayerMessage - pause");
			m_paused = true;
			break;
		case PlayerMessage::resume:
			eDebug("eServiceApp::gotExtPlayerMessage - resume");
			m_paused = false;
			restoreCachedAudioTrack();
			if (m_has_selected_subtitle_track && my_subtitle_sync_timer)
				my_subtitle_sync_timer->start(1, true);
			break;
		case PlayerMessage::error:
			eDebug("eServiceApp::gotExtPlayerMessage - error");
			if (m_has_event_slot) m_event_slot(this, evUser + 12);
			break;
		case PlayerMessage::videoSizeChanged:
		{
			eDebug("eServiceApp::gotExtPlayerMessage - videoSizeChanged");
			videoStream v;
			if (!player->videoGetTrackInfo(v,0))
			{
				m_width = v.width;
				m_height = v.height;
			}
			if (m_has_event_slot) m_event_slot(this, evVideoSizeChanged);
			break;
		}
		case PlayerMessage::videoFramerateChanged:
		{
			eDebug("eServiceApp::gotExtPlayerMessage - videoFramerateChanged");
			videoStream v;
			if (!player->videoGetTrackInfo(v,0))
			{
				m_framerate = v.framerate;
			}
			if (m_has_event_slot) m_event_slot(this, evVideoFramerateChanged);
			break;
		}
		case PlayerMessage::videoProgressiveChanged:
		{
			eDebug("eServiceApp::gotExtPlayerMessage - videoProgressiveChanged");
			videoStream v;
			if (!player->videoGetTrackInfo(v,0))
			{
				m_progressive = v.progressive;
			}
			if (m_has_event_slot) m_event_slot(this, evVideoProgressiveChanged);
			break;
		}
		case PlayerMessage::audioTrackChanged:
		{
			/* a_added (spaet einsetzender HLS-Ton, skyjet18 2736be2): die
			 * zuerst leere Tonspurliste ist jetzt echt gefuellt, Infobar
			 * soll Tonspurname/-codec neu abfragen. */
			eDebug("eServiceApp::gotExtPlayerMessage - audioTrackChanged");
			if (m_reconnect_audio_track > 0 && player->audioTrackCount() > m_reconnect_audio_track)
			{
				int track = m_reconnect_audio_track;
				m_reconnect_audio_track = -1;
				m_cached_audio_track = -1;
				SALOG("live reconnect: restoring audio track %d", track);
				player->audioSelectTrack(track);
			}
			else
			{
				restoreCachedAudioTrack();
			}
			if (m_has_event_slot) m_event_slot(this, evUpdatedInfo);
			break;
		}
		case PlayerMessage::audioTracksChanged:
		{
			/* Fallback, falls a_l erst nach a_c eintrifft. */
			if (m_reconnect_audio_track > 0 && player->hasCurrentAudio() && player->audioTrackCount() > m_reconnect_audio_track)
			{
				int track = m_reconnect_audio_track;
				m_reconnect_audio_track = -1;
				m_cached_audio_track = -1;
				SALOG("live reconnect: restoring audio track %d (late a_l)", track);
				player->audioSelectTrack(track);
				if (m_has_event_slot) m_event_slot(this, evUpdatedInfo);
			}
			else if (player->hasCurrentAudio() && m_cached_audio_track >= 0)
			{
				restoreCachedAudioTrack();
			}
			break;
		}
		case PlayerMessage::subtitleTracksChanged:
		{
			/* Eingebettete Untertitel erst wiederherstellen, nachdem s_l eingetroffen
			 * ist (bei PLAYBACK_PLAY ist mSubtitleStreams noch leer). */
			if (m_reconnect_subtitle && m_has_selected_subtitle_track && isEmbeddedTrack(m_selected_subtitle_track))
			{
				int pid = m_selected_subtitle_track.pid;
				if (pid >= 0 && pid < player->subtitleTrackCount())
				{
					m_reconnect_subtitle = false;
					SALOG("live reconnect: restoring embedded subtitle track %d (forced_only=%d)",
						pid, m_forced_only_active ? 1 : 0);
					if (m_forced_only_active)
						player->subtitleForcedOnly(true);
					player->subtitleSelectTrack(pid);
					m_subtitle_pages = &m_embedded_subtitle_pages;
					my_subtitle_sync_timer->start(1, true);
				}
			}
			break;
		}
		case PlayerMessage::subtitleAvailable:
			eDebug("eServiceApp::gotExtPlayerMessage - subtitleAvailable");
			if (m_has_selected_subtitle_track && isEmbeddedTrack(m_selected_subtitle_track))
				pullSubtitles();
			else
				discardQueuedSubtitles();
			break;
		case PlayerMessage::subtitleFlush:
			eDebug("eServiceApp::gotExtPlayerMessage - subtitleFlush");
			if (m_has_selected_subtitle_track && isEmbeddedTrack(m_selected_subtitle_track))
			{
				std::queue<subtitleMessage> pulled;
				player->getSubtitles(pulled);
				std::set<std::string> keep;
				std::queue<subtitleMessage> check(pulled);
				for (; !check.empty(); check.pop())
					for (size_t i = 0; i < check.front().images.size(); i++)
						keep.insert(check.front().images[i].file);
				m_prev_subtitle_message = NULL;
				clearEmbeddedSubtitlePages(true, &keep);
				addSubtitles(pulled);
				if (!m_embedded_subtitle_pages.empty())
					my_subtitle_sync_timer->start(1, true);
			}
			else
			{
				discardQueuedSubtitles();
				if (m_has_selected_subtitle_track && isExternalTrack(m_selected_subtitle_track))
				{
					m_prev_subtitle_message = NULL;
					hideTextSubtitle();
					my_subtitle_sync_timer->start(1, true);
				}
			}
			break;
		case PlayerMessage::radioTextAvailable:
		{
			std::string rt, title, artist;
			player->getRadioText(rt, title, artist);
			eDebug("eServiceApp::gotExtPlayerMessage - radioTextAvailable rt=\"%s\" title=\"%s\" artist=\"%s\"", rt.c_str(), title.c_str(), artist.c_str());
			recvMetadata(rt, title, artist);
			break;
		}
		case PlayerMessage::coverAvailable:
			eDebug("eServiceApp::gotExtPlayerMessage - coverAvailable");
			/* VTi MediaPlayer erwartet das eingebettete Cover in /tmp/.id3coverart
			 * ueber iPlayableService.evUser+13 (identisch zu eServiceMP3). */
			if (m_has_event_slot) m_event_slot(this, evUser + 13);
			break;
		case PlayerMessage::windStart:
			eDebug("eServiceApp::gotExtPlayerMessage - windStart");
			if (m_has_event_slot) m_event_slot(this, evSOF);
			break;
		case PlayerMessage::windEnd:
			eDebug("eServiceApp::gotExtPlayerMessage - windEnd");
			if (m_has_event_slot) m_event_slot(this, evEOF);
			break;
		case PlayerMessage::chaptersChanged:
		{
			/* Kapitel nur zur Laufzeit als CueSheet-Marken (Typ 2) einblenden,
			 * niemals in die .cuts-Datei schreiben. */
			std::vector<chapterEntry> chapters;
			player->getChapters(chapters);
			std::set<pts_t> next_marks;
			for (std::vector<chapterEntry>::const_iterator i(chapters.begin()); i != chapters.end(); ++i)
			{
				if (i->start_ms > 0)
					next_marks.insert((pts_t)i->start_ms * 90);
			}
			if (next_marks != m_chapter_marks)
			{
				m_chapter_marks.swap(next_marks);
				SALOG("chapters: %zu chapters (%zu runtime marks)", chapters.size(), m_chapter_marks.size());
				if (m_has_event_slot) m_event_slot(this, evCuesheetChanged);
			}
			break;
		}
		default:
			eDebug("eServiceApp::gotExtPlayerMessage - unhandled message");
			break;
	}
}

void eServiceApp::recvMetadata(const std::string &radiotext, const std::string &title, const std::string &artist)
{
	m_radiotext = radiotext;
	/* Doppelzeilen im OSD vermeiden: RtpText nur setzen, wenn abweichend von RadioText */
	m_rtptext = (title != radiotext && !title.empty()) ? title : "";
	m_meta_title = title;
	m_meta_artist = artist;

	if (m_has_event_slot)
	{
		m_event_slot(this, evUpdatedRadioText);
		if (!m_rtptext.empty())
			m_event_slot(this, evUpdatedRtpText);
		m_event_slot(this, evUpdatedInfo);
	}
}

// __iRdsDecoder
std::string eServiceApp::getText(int x)
{
	if (x == RtpText)
		return m_rtptext;
	return m_radiotext;
}

SWIG_PYOBJECT(ePyObject) eServiceApp::getRassInteractiveMask()
{
	Py_RETURN_NONE;
}

// __iPlayableService
RESULT eServiceApp::connectEvent(const SigC::Slot2< void, iPlayableService*, int >& event, ePtr< eConnection >& connection)
{
	SALOG("eServiceApp::connectEvent: ENTER");
	m_event_slot = event;
	m_has_event_slot = true;

	// VTi ABI workaround: zero-initialize connection memory.
	// Since eConnection inherits DECLARE_REF, it contains a pthread_mutex_t at offset 12.
	// Because eConnection has no constructor that zeroes the mutex, and operator new does not zero memory,
	// the mutex contains garbage. Zeroing the allocated memory provides a clean, zeroed mutex (PTHREAD_MUTEX_INITIALIZER).
	void *buf = ::operator new(sizeof(eConnection) + 256);
	__builtin_memset(buf, 0, sizeof(eConnection) + 256);
	eConnection *conn = ::new(buf) eConnection((iPlayableService*)this, SigC::Connection());

	connection = conn;
	SALOG("eServiceApp::connectEvent: LEAVE");
	return 0;
}

/* connection.h (VTi stub) only declares eConnection::AddRef()/Release() via
   DECLARE_REF without a body, expecting the real enigma2 binary to provide
   them (and thus the vtable) externally. Neither symbol is exported in the
   binary's dynamic symbol table on ARM or MIPS; ARM's dynamic linker
   tolerates the resulting undefined vtable reference (lazy/never actually
   dereferenced in practice), MIPS's does not and refuses to dlopen the
   plugin at all ("undefined symbol: _ZTV11eConnection"). Provide my own
   trivial ref-counting implementation so the vtable is emitted locally
   instead of expected from outside. */
DEFINE_REF(eConnection);

/* ebase.h (VTi stub) declares eTimer::startLongTimer(int) without a body,
   same as start()/stop()/changeInterval() — all four are meant to resolve
   externally against the real enigma2 binary. start()/stop() are proven to
   work (used extensively throughout this file already), but startLongTimer()
   is new (only reachable via the previously-dead HAVE_EPG code) and refuses
   to resolve at all on MIPS ("undefined symbol: _ZN6eTimer14startLongTimerEi"),
   blocking dlopen entirely. Rather than rely on whatever mechanism resolves
   the other three, implement startLongTimer() ourselves purely in terms of
   the already-working public start(long msec, bool singleShot), replicating
   the real implementation's effect (a single-shot timer seconds*1000ms out)
   without touching any private members. */
void eTimer::startLongTimer(int seconds)
{
	start(seconds > 0 ? (long)seconds * 1000L : 0L, true);
}

RESULT eServiceApp::start()
{
	SALOG("eServiceApp::start: ENTER");
	// Muss lange vor dem asynchronen PlayerMessage::start/evStart geladen sein,
	// da InfoBarCueSheetSupport.__serviceStarted() synchron an evStart haengt
	// und sofort getCutList() abfragt. Braucht nur die Datei von der Platte,
	// keine Player-Position - kein Warten auf den Player noetig.
	if (isLocalFile()) loadCuesheet();
	std::string path_str(m_ref.path);
	HeaderMap rawHeaders = getHeaders(m_ref.path);
	CencKeys cencKeys = extractCencKeys(rawHeaders);
	HeaderMap headers = filterHttpHeaders(rawHeaders);
	if (options->HLSExplorer && options->autoSelectStream)
	{
		if (!m_subservices_checked)
		{
			fillSubservices();
			m_subservices_checked = true;
		}
		size_t subservice_num = m_subservice_vec.size();
		if (subservice_num)
		{
			M3U8StreamInfo subservice = *(m_subservice_vec.begin());
			unsigned int subservice_flag = m_ref.getUnsignedData(7);
			bool bitrate_selection = (!subservice_flag || subservice_flag >= SUBSERVICES_BITRATEKB_START);
			if (bitrate_selection)
			{
				unsigned int bitrate = 0;
				if (subservice_flag)
					bitrate = (subservice_flag - SUBSERVICES_BITRATEKB_START);
				else
					bitrate = options->connectionSpeedInKb;
				// vector is sorted from best to lowest quality in fillSubservices
				std::vector<M3U8StreamInfo>::const_reverse_iterator it(m_subservice_vec.rbegin());
				while(it != m_subservice_vec.rend())
				{
					if (it->bitrate > bitrate * 1000L)
					{
						if (it != m_subservice_vec.rbegin())
							subservice = *(--it);
						else
							subservice = *(it);
						break;
					}
					it++;
				}
				SALOG("start: HLS selected bitrate=%lu", subservice.bitrate);
			}
			else
			{
				unsigned int subservice_idx = subservice_flag - SUBSERVICES_INDEX_START;
				if (subservice_idx < subservice_num)
				{
					subservice = m_subservice_vec[subservice_idx];
				}
				else
				{
					eWarning("eServiceApp::start - subservice_idx(%u) >= subservice_num(%zu), assuming lowest quality",
						subservice_idx, subservice_num);
					subservice = *(m_subservice_vec.end() - 1);
				}
			}
			path_str = subservice.url;
			headers = subservice.headers;
		}
	}
	// don't pass fragment part to player
	std::string cleanUrl = Url(path_str).url();
	if (g_debugLoggingEnabled)
	{
		FILE *_f = fopen("/tmp/serviceapp.log", "a");
		if (_f) {
			fprintf(_f, "[serviceapp] start: url='%s' headers=%zu\n", cleanUrl.c_str(), headers.size());
			for (HeaderMap::const_iterator it(headers.begin()); it != headers.end(); it++)
				fprintf(_f, "[serviceapp] start: header '%s'='%s'\n", it->first.c_str(), it->second.c_str());
			fclose(_f);
		}
	}
	player->setCencKeys(cencKeys);
	player->start(cleanUrl, headers);
	return 0;
}

RESULT eServiceApp::stop()
{
	SALOG("stop: called");
	m_stopping = true;
	/* Prevent stale evEOF/evStopped from reaching enigma2 after we return.
	   The pollTimer can still fire while enigma2 is cleaning up; without this
	   guard a second evStopped/evEOF fires and corrupts enigma2 state. */
	m_has_event_slot = false;
	m_radiotext.clear();
	m_rtptext.clear();
	m_meta_title.clear();
	m_meta_artist.clear();
	if (my_live_reconnect_timer) my_live_reconnect_timer->stop();
	if (my_live_check_timer) my_live_check_timer->stop();
	if (my_subtitle_sync_timer) my_subtitle_sync_timer->stop();
	if (my_event_updated_info_timer) my_event_updated_info_timer->stop();
	if (my_nownext_timer) my_nownext_timer->stop();

	// Resume-Bookmark: letzte Wiedergabeposition als Typ-3-Eintrag speichern,
	// bevor player->stop() die IPC-Verbindung beendet (danach schlagen
	// getPlayPosition()/getLength() fehl). Bit 2 von m_cutlist_enabled ist
	// das "nicht merken"-Flag (analog eDVBServicePlay::stop()).
	if (isLocalFile() && ((m_cutlist_enabled & 2) == 0))
	{
		pts_t play_position, length;
		if (getPlayPosition(play_position) == 0)
		{
			for (std::multiset<cueEntry>::iterator i(m_cue_entries.begin()); i != m_cue_entries.end();)
			{
				if (i->what == 3)
				{
					m_cue_entries.erase(i);
					i = m_cue_entries.begin();
					continue;
				}
				++i;
			}

			if (getLength(length) != 0)
				length = 0;

			if (length > 0)
			{
				// Nach echtem Dateiende laeuft der vom Hardware-Decoder gemeldete
				// PLAYBACK_PTS frei weiter (kein neues Material mehr, das die interne
				// Uhr korrigieren koennte), statt am Dateiende einzufrieren - bei einem
				// Test bis zu einem Vielfachen der tatsaechlichen Laenge beobachtet.
				// Ohne diese Kappung wuerde ein nach Fertigschauen gespeicherter
				// Resume-Punkt weit ueber der Laenge liegen; die GUI (Fortschrittsbalken
				// in Filmliste/Moviewall) wertet so einen Wert offenbar als ungueltig
				// und zeigt stattdessen "gerade erst begonnen" statt "fertig gesehen".
				if (play_position > length)
					play_position = length;
				m_cue_entries.insert(cueEntry(play_position, 3));
				m_cuesheet_changed = true;
			}
		}
		if (m_cuesheet_changed) saveCuesheet();
	}

	player->stop();
	if (m_subtitle_pages == &m_embedded_subtitle_pages)
		clearEmbeddedSubtitlePages(true);
	SALOG("stop: player->stop() done");
	return 0;
}

#define SAPP_FFERRTAG(a, b, c, d) (-(int)((unsigned)(a) | ((unsigned)(b) << 8) | ((unsigned)(c) << 16) | ((unsigned)(d) << 24)))

bool eServiceApp::isLiveStream()
{
	if (isLocalFile() || m_ref.path.compare(0, 7, "file://") == 0)
		return false;
	if (!m_player_started)
		return m_live_reconnects > 0;
	return player->lengthMs() <= 0;
}

bool eServiceApp::isPermanentPlayerError()
{
	if (player->exitCode() == 1)
		return true;
	errorMessage e;
	if (player->getErrorMessage(e) != 0)
		return false;
	switch (e.code)
	{
		case -2:  // ENOENT
		case -13: // EACCES
		case SAPP_FFERRTAG(0xF8, '4', '0', '0'):
		case SAPP_FFERRTAG(0xF8, '4', '0', '1'):
		case SAPP_FFERRTAG(0xF8, '4', '0', '3'):
		case SAPP_FFERRTAG(0xF8, '4', '0', '4'):
		case SAPP_FFERRTAG(0xF8, '4', 'X', 'X'):
			SALOG("live reconnect: permanent player error %d (%s), no reconnect", e.code, e.message.c_str());
			return true;
		default:
			return false;
	}
}

void eServiceApp::checkLiveRestart()
{
	ePtr<iPlayableService> guard = this;
	pts_t pos = 0;
	if (getPlayPosition(pos) < 0)
		return;
	if (pos > m_max_position)
	{
		m_max_position = pos;
		return;
	}
	/* Bei einem VOD ohne Laengenangabe startet FFmpeg mit reconnect_streamed=1
	 * am Ende wieder bei Byte 0: Position springt von > 30 s auf < 10 s zurueck. */
	if (m_max_position - pos > 30 * 90000LL && pos < 10 * 90000LL)
	{
		SALOG("live reconnect: position jumped back from %lld to %lld s (VOD without length), stopping",
			(long long)(m_max_position / 90000), (long long)(pos / 90000));
		if (my_live_check_timer)
			my_live_check_timer->stop();
		m_ffmpeg_reconnect = false;
		m_not_live = true;
		player->stop();
		if (m_has_event_slot) m_event_slot(this, evEOF);
	}
}

void eServiceApp::liveReconnect()
{
	ePtr<iPlayableService> guard = this;
	if (m_stopping)
		return;
	SALOG("live reconnect: reconnecting %s", redactUrlForLog(m_ref.path).c_str());
	int audio_track = player ? player->audioGetCurrentTrackNum() : 0;
	if (audio_track > 0)
		m_reconnect_audio_track = audio_track;
	m_reconnect_channel = player ? player->audioGetChannel() : STEREO;
	if (my_subtitle_sync_timer)
		my_subtitle_sync_timer->stop();
	if (my_event_updated_info_timer)
		my_event_updated_info_timer->stop();
	if (my_live_check_timer)
		my_live_check_timer->stop();
	m_prev_subtitle_message = NULL;
	clearEmbeddedSubtitlePages(true);
	m_decoder_time_valid_state = 0;
	m_prev_decoder_time = -1;
	if (m_has_selected_subtitle_track && isEmbeddedTrack(m_selected_subtitle_track))
		m_reconnect_subtitle = true;
	if (player)
	{
		player->stop();
		delete player;
		player = 0;
	}
	if (extplayer)
	{
		delete extplayer;
		extplayer = 0;
	}
	extplayer = createPlayer(m_ref);
	if (extplayer && m_ffmpeg_reconnect)
	{
		extplayer->setLiveStream(true);
		m_max_position = 0;
		if (my_live_check_timer)
			my_live_check_timer->start(1000, false);
	}
	player = new PlayerBackend(extplayer);
	player->gotPlayerMessage = [this](int msg) { gotExtPlayerMessage(msg); };
	m_player_started = false;
	m_paused = false;
	m_reconnected = true;
	start();
}

// __iPausableService
RESULT eServiceApp::pause()
{
	eDebug("eServiceApp::pause");
	player->pause();
	return 0;
}

RESULT eServiceApp::unpause()
{
	player->resume();
	return 0;
}

RESULT eServiceApp::setSlowMotion(int ratio)
{
	eDebug("eServiceApp::setSlowMotion - ratio = %d", ratio);
	return -1;
}

RESULT eServiceApp::setFastForward(int ratio)
{
	eDebug("eServiceApp::setFastForward - ratio = %d", ratio);
	if (ratio == 0 || ratio == 1)
	{
		return player ? player->resume() : -1;
	}
	pts_t length = 0;
	if (!player || !player->canWind() || isNonSeekableLiveStream() ||
	    getLength(length) < 0 || length <= 0)
	{
		return -1;
	}
	m_paused = false;
	return player->fastForward(ratio);
}


// __iSeekableService
RESULT eServiceApp::getLength(pts_t& pts)
{
	//eDebug("eServiceApp::getLength");
	pts = 0;
	int length;
	if (player->getLength(length) < 0)
	{
		return -1;
	}
	// (pts_t) Cast noetig: length*90 wuerde sonst in 32-Bit int gerechnet und
	// bei Laenge > ca. 6,6h (length > INT_MAX/90) ueberlaufen, siehe Fund beim
	// iCueSheet-Test mit einer 8,6h-Datei (getLength lieferte dadurch <= 0,
	// Resume-Bookmark wurde faelschlich nie geschrieben).
	pts = (pts_t)length * 90;
	return 0;
}

bool eServiceApp::isNonSeekableLiveStream() const
{
	return m_ref.path.find("://") != std::string::npos
		&& m_ref.path.compare(0, 7, "file://") != 0
		&& player && player->hasReportedLength() && player->lengthMs() <= 0;
}

RESULT eServiceApp::seekTo(pts_t to)
{
	eDebug("eServiceApp::seekTo - position = %lld", to);
	if (isNonSeekableLiveStream())
	{
		SALOG("eServiceApp::seekTo - rejected for live stream without length");
		return -1;
	}
	/* EMC ruft bei evStart und bei Resume->"Nein" (playLastCB(False)) automatisch
	 * jumpToFirstMark() auf. Reine Kapitelmarken duerfen dort nicht angesprungen
	 * werden. Liegt dahinter aber eine echte .cuts-Marke innerhalb von EMCs
	 * Sprungfenster, direkt auf diese echte Marke umleiten, sonst ablehnen. */
	if (m_chapter_marks.count(to) && !m_file_mark_pts.count(to)
			&& isCalledFromPythonFunc("jumpToFirstMark", NULL))
	{
		pts_t cur = 0;
		if (getPlayPosition(cur) < 0)
			cur = 0;
		pts_t min_pts = cur + 180000LL;
		pts_t margin = getEmcJumpMarginPts();
		pts_t len = 0;
		if (getLength(len) < 0 || len <= 0)
			len = 486000000LL;
		pts_t middle = len / 2;

		pts_t user_mark = -1;
		for (std::set<pts_t>::const_iterator it = m_file_mark_pts.begin(); it != m_file_mark_pts.end(); ++it)
		{
			if (*it > min_pts && *it < margin && *it < middle)
			{
				user_mark = *it;
				break;
			}
		}
		if (user_mark >= 0)
		{
			SALOG("eServiceApp::seekTo - redirecting EMC jumpToFirstMark from chapter %lld to user mark %lld",
				(long long)to, (long long)user_mark);
			to = user_mark;
		}
		else
		{
			SALOG("eServiceApp::seekTo - rejected jumpToFirstMark to chapter mark %lld", (long long)to);
			return -1;
		}
	}
	bool pauseAfterSeek = false;
	pts_t length = 0;
	if (to == -1 && player && player->canWind() && getLength(length) == 0 && length > 90000)
	{
		/* VTi __evEOF setzt SEEK_STATE_EOF ohne Pause und ruft seekTo(-1) auf.
		 * 1 s vor dem Ende positionieren und pausieren, damit der Film dort
		 * stehenbleibt und erst nach Play ins regulaere EOF (on_movie_eof)
		 * laeuft. */
		to = length - 90000;
		pauseAfterSeek = true;
	}
	else if (to < 0)
	{
		to = 0;
	}
	else if (getLength(length) < 0)
	{
		eWarning("eServiceApp::seekTo - cannot get length");
	}
	else if (length > 0 && to > length)
	{
		stop();
		return 0;
	}
	player->seekToMs(int(to/90));
	if (pauseAfterSeek)
	{
		SALOG("eServiceApp::seekTo(-1) - pausing 1s before EOF (to=%lld)", (long long)to);
		player->pause();
	}

	m_prev_decoder_time = -1;
	m_decoder_time_valid_state = 0;
	if (m_has_selected_subtitle_track)
	{
		my_subtitle_sync_timer->start(1, true);
	}
	return 0;
}

RESULT eServiceApp::seekRelative(int direction, pts_t to)
{
	eDebug("eServiceApp::seekRelative - position = %lld", direction*to);
	if (isNonSeekableLiveStream())
	{
		SALOG("eServiceApp::seekRelative - rejected for live stream without length");
		return -1;
	}
	pts_t position;
	if (getPlayPosition(position) < 0)
	{
		eWarning("eServiceApp::seekRelative - cannot get play position");
		return -1;
	}
	return seekTo(position + (to * direction));
}

RESULT eServiceApp::getPlayPosition(pts_t& pts)
{
	//eDebug("eServiceApp::getPlayPosition");
	pts = 0;
	int position;
	if (player->getPlayPosition(position) < 0)
	{
		return -1;
	}
	// Gleicher 32-Bit-Overflow-Fix wie in getLength() - waere sonst nach ca.
	// 6,6h Wiedergabeposition betroffen.
	pts = (pts_t)position * 90;
	return 0;
}

RESULT eServiceApp::setTrickmode(int trick)
{
	eDebug("eServiceApp::setTrickmode = %d", trick);
	return -1;
}

RESULT eServiceApp::isCurrentlySeekable()
{
	eDebug("eServiceApp::isCurrentlySeekable");
	/* VTi prueft Bit 0 (& 1) fuer Springen/Pause und Bit 1 (& 2) fuer Spulen.
	 * Niemals 0 zurueckgeben, damit Pause und Zifferntasten im MoviePlayer
	 * auch bei Live-Streams aktiv bleiben. */
	pts_t length = 0;
	if (player && player->canWind() && !isNonSeekableLiveStream() &&
	    getLength(length) == 0 && length > 0)
	{
		return 3;
	}
	return 1;
}


// __iCueSheet
// Nur lokale Dateien bekommen ein Cue-Sheet (.cuts-Datei neben der Datei,
// gleiches Muster wie die externe .srt-Untertitel-Erkennung). Fuer
// Netzwerk-Streams gibt es dafuer in Enigma2 keine Konvention - dort greift
// stattdessen automatisch der vorhandene, service-unabhaengige Python-seitige
// ResumePoints-Fallback (InfoBarGenerics.py), der nur iSeekableService braucht.
bool eServiceApp::isLocalFile() const
{
	return isLocalFilePath(m_ref.path);
}

RESULT eServiceApp::cueSheet(ePtr<iCueSheet> &ptr)
{
	if (isLocalFile())
	{
		ptr = this;
		return 0;
	}
	ptr = 0;
	return -1;
}

PyObject *eServiceApp::getCutList()
{
	PyObject *list = PyList_New(0);

	std::multiset<cueEntry> entries(m_cue_entries);
	/* Laufzeit-Kapitelmarken einmischen, die noch nicht als echte Marke in .cuts stehen. */
	for (std::set<pts_t>::const_iterator c(m_chapter_marks.begin()); c != m_chapter_marks.end(); ++c)
	{
		bool found = false;
		for (std::multiset<cueEntry>::const_iterator i(m_cue_entries.begin()); i != m_cue_entries.end(); ++i)
		{
			if (i->what == 2 && i->where == *c)
			{
				found = true;
				break;
			}
		}
		if (!found)
			entries.insert(cueEntry(*c, 2));
	}

	for (std::multiset<cueEntry>::const_iterator i(entries.begin()); i != entries.end(); ++i)
	{
		PyObject *tuple = PyTuple_New(2);
		PyTuple_SET_ITEM(tuple, 0, PyLong_FromLongLong(i->where));
		PyTuple_SET_ITEM(tuple, 1, PyLong_FromLong(i->what));
		PyList_Append(list, tuple);
		Py_DECREF(tuple);
	}

	return list;
}

void eServiceApp::setCutList(SWIG_PYOBJECT(ePyObject) list)
{
	if (!PyList_Check(list))
		return;

	Py_ssize_t size = PyList_Size(list);
	m_cue_entries.clear();
	std::set<pts_t> next_file_marks;

	for (Py_ssize_t i = 0; i < size; ++i)
	{
		PyObject *tuple = PyList_GET_ITEM(list, i);
		if (!PyTuple_Check(tuple) || PyTuple_Size(tuple) != 2)
		{
			eDebug("[eServiceApp] setCutList: skipping malformed cutlist entry");
			continue;
		}
		PyObject *ppts = PyTuple_GET_ITEM(tuple, 0);
		PyObject *ptype = PyTuple_GET_ITEM(tuple, 1);
		// PyLong_Check allein reicht nicht: Python-2-Code (z.B. EnhancedMovieCenter) baut
		// Cutlist-Tupel oft aus kleinen int-Literalen (etwa CUT_TYPE_MARK = 2) statt long,
		// PyLong_Check liefert dafuer False. Da m_cue_entries oben schon bedingungslos
		// geleert wurde, fuehrte das bisher dazu, dass JEDER Eintrag verworfen wurde und
		// die gesamte Cutlist (alle Sprungmarken) beim naechsten saveCuesheet() verschwand.
		if (!((PyLong_Check(ppts) || PyInt_Check(ppts)) && (PyLong_Check(ptype) || PyInt_Check(ptype))))
		{
			eDebug("[eServiceApp] setCutList: cutlist entries need to be (pts, type)-tuples");
			continue;
		}
		pts_t pts = PyLong_AsLongLong(ppts);
		int type = PyLong_AsLong(ptype);
		/* Laufzeit-Kapitelmarken, die nicht schon vom Nutzer gesetzt waren, nie in
		 * m_cue_entries/.cuts uebernehmen (z.B. bei InfoBarCueSheetSupport.uploadCuesheet()). */
		if (type == 2 && m_chapter_marks.count(pts) && !m_file_mark_pts.count(pts))
			continue;
		m_cue_entries.insert(cueEntry(pts, type));
		if (type == 2)
			next_file_marks.insert(pts);
	}
	m_file_mark_pts.swap(next_file_marks);
	m_cuesheet_changed = true;

	if (m_has_event_slot) m_event_slot(this, evCuesheetChanged);
}

void eServiceApp::setCutListEnable(int enable)
{
	// Reiner Flag-Speicher (u.a. Bit 2 = "letzte Position nicht merken",
	// ausgewertet beim Schreiben des Resume-Bookmarks in stop()). Kein
	// automatisches Ueberspringen von Marker-Bereichen beim Abspielen -
	// siehe Kommentar am m_cue_entries-Member in serviceapp.h.
	m_cutlist_enabled = enable;
}

void eServiceApp::loadCuesheet()
{
	std::string filename = m_ref.path + ".cuts";

	m_cue_entries.clear();
	m_file_mark_pts.clear();

	FILE *f = fopen(filename.c_str(), "rb");
	if (f)
	{
		while (1)
		{
			unsigned long long where;
			unsigned int what;

			if (!fread(&where, sizeof(where), 1, f))
				break;
			if (!fread(&what, sizeof(what), 1, f))
				break;

			where = be64toh(where);
			what = ntohl(what);

			if (what > 3)
				break;

			m_cue_entries.insert(cueEntry(where, what));
			if (what == 2)
				m_file_mark_pts.insert(where);
		}
		fclose(f);
		SALOG("loadCuesheet: %s has %zu entries", filename.c_str(), m_cue_entries.size());
	}
	else
	{
		SALOG("loadCuesheet: no cuts file at %s", filename.c_str());
	}

	m_cuesheet_changed = false;

	if (m_has_event_slot) m_event_slot(this, evCuesheetChanged);
}

void eServiceApp::saveCuesheet()
{
	// nur speichern, wenn die Hauptdatei noch da/lesbar ist (analog eDVBServicePlay)
	if (::access(m_ref.path.c_str(), R_OK) < 0)
	{
		SALOG("saveCuesheet: main file not readable, skipping: %s", m_ref.path.c_str());
		return;
	}

	std::string filename = m_ref.path + ".cuts";

	FILE *f = fopen(filename.c_str(), "wb");
	if (f)
	{
		for (std::multiset<cueEntry>::iterator i(m_cue_entries.begin()); i != m_cue_entries.end(); ++i)
		{
			unsigned long long where = htobe64(i->where);
			unsigned int what = htonl(i->what);
			fwrite(&where, sizeof(where), 1, f);
			fwrite(&what, sizeof(what), 1, f);
		}
		fclose(f);
		SALOG("saveCuesheet: wrote %s (%zu entries)", filename.c_str(), m_cue_entries.size());
	}
	else
	{
		SALOG("saveCuesheet: could not open for writing: %s", filename.c_str());
	}

	m_cuesheet_changed = false;
}


/* Bildet exteplayer3s Encoding-Kuerzel (z.B. "V_HEVC", aus dem "e"-Feld im
 * JSON) auf die offiziellen Enigma2/Broadcom-sVideoType-Werte ab (siehe
 * ServiceInfo.py/VideoInfo.py der echten VTi-Firmware). Ohne diese Abbildung
 * liefert eServiceApp::getInfo(sVideoType) immer resNA (-1). */
static int videoEncodingToVideoType(const std::string &encoding)
{
	if (encoding == "V_MPEG2") return 0;
	if (encoding == "V_MPEG4/ISO/AVC") return 1;
	if (encoding == "V_H263") return 2;
	if (encoding == "V_VC1") return 3;
	if (encoding == "V_MPEG4") return 4;
	if (encoding == "V_WMV") return 5;
	if (encoding == "V_MPEG1") return 6;
	if (encoding == "V_HEVC") return 7;
	if (encoding == "V_VP8") return 8;
	if (encoding == "V_VP9") return 9;
	if (encoding == "V_AVS") return 16;
	if (encoding == "V_VP6") return 18;
	if (encoding == "V_MJPEG") return 30;
	if (encoding == "V_AVS2") return 40;
	return -1; // resNA
}

/* Lesbare Kurzform fuer sTagVideoCodec, analog zu den bereits lesbaren
 * VTi-Standard-Tags (sTagAudioCodec etc. zeigen auch sonst nie das interne
 * Matroska-Praefix an). Fallback auf das rohe Encoding, falls unbekannt. */
static std::string videoEncodingToReadable(const std::string &encoding)
{
	if (encoding == "V_MPEG2") return "MPEG2";
	if (encoding == "V_MPEG4/ISO/AVC") return "H.264";
	if (encoding == "V_H263") return "H.263";
	if (encoding == "V_VC1") return "VC1";
	if (encoding == "V_MPEG4") return "MPEG4";
	if (encoding == "V_WMV") return "WMV";
	if (encoding == "V_MPEG1") return "MPEG1";
	if (encoding == "V_HEVC") return "HEVC";
	if (encoding == "V_VP8") return "VP8";
	if (encoding == "V_VP9") return "VP9";
	if (encoding == "V_AVS") return "AVS";
	if (encoding == "V_VP6") return "VP6";
	if (encoding == "V_MJPEG") return "MJPEG";
	if (encoding == "V_AVS2") return "AVS2";
	return encoding;
}

/* Lesbare Kurzform fuer sTagAudioCodec. getDescription() (iAudioTrackInfo,
 * Tonspurmenue) behaelt bewusst das gewohnte "A_*"-Praefix, hier geht es nur
 * um die Infobar/ServiceInfo-Anzeige. */
static std::string audioEncodingToReadable(const std::string &encoding)
{
	if (encoding == "A_EAC3") return "E-AC3";
	if (encoding == "A_AC3") return "AC3";
	if (encoding == "A_AAC" || encoding == "A_AAC_LATM") return "AAC";
	if (encoding == "A_DTS") return "DTS";
	if (encoding == "A_MP3") return "MP3";
	/* "A_MPEG/L3" ist trotz des Namens tatsaechlich MP2 (AV_CODEC_ID_MP2,
	 * container_ffmpeg.c), "A_MPEG/L2" wird dort nie erzeugt. */
	if (encoding == "A_MPEG/L3") return "MPEG";
	if (encoding == "A_PCM" || encoding == "A_LPCM" || encoding == "A_IPCM") return "PCM";
	if (encoding == "A_WMA") return "WMA";
	if (encoding == "A_WMA/PRO") return "WMA Pro";
	if (encoding == "A_VORBIS") return "Vorbis";
	if (encoding == "A_OPUS") return "Opus";
	return encoding;
}

/* Lesbare Kurzform fuer den echten Quell-Codec (audioStream::source_codec,
 * aus exteplayer3s avcodec_get_name()), fuer sTagAudioCodec wenn die
 * description() wegen Software-Decode nur noch "A_IPCM"/"A_LPCM" ist (siehe
 * audioEncodingToReadable() oben). Leerer Rueckgabewert loest dort den
 * Fallback auf die rohe description() aus. */
static std::string sourceCodecToReadable(const std::string &codec)
{
	if (codec.empty() || codec == "none" || codec == "unknown_codec") return "";
	if (codec == "aac" || codec == "aac_latm") return "AAC";
	if (codec == "ac3") return "AC3";
	if (codec == "eac3") return "E-AC3";
	if (codec == "dts") return "DTS";
	if (codec == "truehd") return "TrueHD";
	if (codec == "mlp") return "MLP";
	if (codec == "flac") return "FLAC";
	if (codec == "mp3") return "MP3";
	/* mp2 ist bei uns schon immer als "MPEG" bezeichnet, siehe
	 * audioEncodingToReadable()/"A_MPEG/L3" oben. */
	if (codec == "mp2") return "MPEG";
	if (codec == "opus") return "Opus";
	if (codec == "vorbis") return "Vorbis";
	if (codec == "wmav1" || codec == "wmav2") return "WMA";
	if (codec == "wmapro") return "WMA Pro";
	if (codec == "wmalossless") return "WMA Lossless";
	if (codec == "amr_nb" || codec == "amr_wb") return "AMR";
	if (codec.compare(0, 4, "pcm_") == 0) return "PCM";
	return codec;
}

/* Kanalanzahl in Broadcast-Notation, z.B. fuer sTagChannelMode und zum
 * Anhaengen an getDescription() (siehe eServiceApp::getTrackInfo()). */
static std::string formatAudioChannels(int channels)
{
	switch (channels)
	{
	case 1: return "1.0";
	case 2: return "2.0";
	case 3: return "2.1";
	case 4: return "4.0";
	case 5: return "5.0";
	case 6: return "5.1";
	case 7: return "6.1";
	case 8: return "7.1";
	default:
		if (channels > 8)
		{
			char buf[16];
			snprintf(buf, sizeof(buf), "%d.0", channels);
			return buf;
		}
		return "";
	}
}

// __iAudioTrackSelection
void eServiceApp::restoreCachedAudioTrack()
{
	if (m_paused || m_cached_audio_track < 0 || !player)
		return;
	if (m_cached_audio_track >= player->audioTrackCount())
		return;
	int wanted = m_cached_audio_track;
	m_cached_audio_track = -1;
	if (player->audioGetCurrentTrackNum() == wanted)
		return;
	SALOG("audio cache: restoring track %d for %s", wanted, m_audio_cache_key.c_str());
	player->audioSelectTrack(wanted);
	if (m_has_event_slot) m_event_slot(this, evUpdatedInfo);
}

void eServiceApp::saveAudioTrack(int track)
{
	if (m_audio_cache_key.empty() || !isAudioUseCacheEnabled())
		return;
	storeCachedAudioTrack(m_audio_cache_key, track);
}

int eServiceApp::getNumberOfTracks()
{
	eDebug("eServiceApp::getNumberOfTracks");
	return player->audioGetNumberOfTracks(500);
}

RESULT eServiceApp::selectTrack(unsigned int i)
{
	eDebug("eServiceApp::selectTrack = %d", i);
	if (m_paused)
	{
		audioStream track;
		if (player->audioGetTrackInfo(track, i) < 0)
			return -1;
		m_reconnect_audio_track = -1;
		m_cached_audio_track = (int)i;
		saveAudioTrack((int)i);
		return 0;
	}
	if (player->audioSelectTrack(i) < 0)
	{
		return -1;
	}
	m_reconnect_audio_track = -1;
	m_cached_audio_track = -1;
	saveAudioTrack((int)i);
	/* Tonspurwechsel (z.B. 2.0 -> 5.1) soll Skins/Plugins, die
	 * sTagChannelMode/sIsMultichannel/sUser+14 abfragen, sofort
	 * benachrichtigen statt erst beim naechsten zufaelligen Update. */
	if (m_has_event_slot) m_event_slot(this, evUpdatedInfo);
	return 0;
}

RESULT eServiceApp::getTrackInfo(iAudioTrackInfo& trackInfo, unsigned int n)
{
	eDebug("eServiceApp::getTrackInfo = %d", n);
	audioStream track;
	if (player->audioGetTrackInfo(track, n) < 0)
	{
		return -1;
	}
	/* Bei Software-Decode (A_IPCM/A_LPCM) macht das rohe Encoding keinen
	 * Sinn fuer die Anzeige, siehe sourceCodecToReadable()/sTagAudioCodec
	 * oben. Mit bekanntem source_codec einen zum Rest des Menues passenden
	 * "A_<CODEC>"-String bauen statt des nichtssagenden A_IPCM, damit auch
	 * fuer nicht-aktive Spuren (sTagAudioCodec liefert nur die aktive) der
	 * echte Quellcodec auslesbar ist. */
	std::string description = track.description;
	if (description == "A_IPCM" || description == "A_LPCM")
	{
		std::string readable = sourceCodecToReadable(track.source_codec);
		if (!readable.empty())
		{
			/* Leerzeichen/Bindestriche raus ("E-AC3" -> "EAC3", "WMA Pro" ->
			 * "WMAPro"), damit das Ergebnis zum kompakten "A_XXX"-Stil der
			 * uebrigen Encoding-Strings passt (betrifft nur Randfaelle bei
			 * aktivem PCM-Audio-Export, siehe exteplayer.c pcmAudioExportRequested). */
			std::string compact;
			for (size_t i = 0; i < readable.size(); ++i)
			{
				if (readable[i] != ' ' && readable[i] != '-')
				{
					compact += readable[i];
				}
			}
			description = "A_" + compact;
		}
	}

	/* Kanalanzahl an die Beschreibung anhaengen (z.B. "A_EAC3 5.1"), damit
	 * sie direkt im VTi-Tonspurmenue erscheint und ueber audioTracks() auch
	 * fuer Drittanbieter-Plugins (nicht nur die aktive Spur) auslesbar ist.
	 * VTis eigener VAudioInfo.py und ServiceInfo.py pruefen Audio-Codecs nur
	 * per Substring/split(), kein Risiko durch den Zusatz. */
	std::string channelsStr = formatAudioChannels(track.channels);
	trackInfo.m_description = channelsStr.empty() ? description : description + " " + channelsStr;
	trackInfo.m_language = track.language_code;
	trackInfo.m_pid = track.id;
	return 0;
}

int eServiceApp::getCurrentTrack()
{
	eDebug("eServiceApp::getCurrentTrack");
	return player->audioGetCurrentTrackNum();
}


// __iAudioChannelSelection
int eServiceApp::getCurrentChannel()
{
	eDebug("eServiceApp::getCurrentChannel");
	if (player->canSelectAudioChannel())
		return player->audioGetChannel();
	return STEREO;
}

RESULT eServiceApp::selectChannel(int i)
{
	eDebug("eServiceApp::selectChannel %d", i);
	if (i != LEFT && i != STEREO && i != RIGHT)
		return -1;
	return player->audioSelectChannel(i);
}


// __iSubtitleOutput
RESULT eServiceApp::enableSubtitles(iSubtitleUser *user, struct SubtitleTrack &track)
{
	my_subtitle_sync_timer->stop();
	bool same_track = m_has_selected_subtitle_track
			&& m_selected_subtitle_track.type == track.type
			&& m_selected_subtitle_track.pid == track.pid
			&& m_selected_subtitle_track.page_number == track.page_number
			&& m_selected_subtitle_track.magazine_number == track.magazine_number
			&& m_selected_subtitle_track.language_code == track.language_code;
	m_prev_subtitle_message = NULL;
	m_subtitle_pages = NULL;
	m_has_selected_subtitle_track = false;

	m_decoder_time_valid_state = 0;
	m_prev_decoder_time = -1;

	ssize_t track_pos = getTrackPosition(track);
	if (track_pos == -1 && m_subtitle_tracks.empty())
	{
		std::vector<struct SubtitleTrack> tracks;
		getSubtitleList(tracks);
		track_pos = getTrackPosition(track);
	}
	if (track_pos == -1)
	{
		eWarning("eServiceApp::enableSubtitles - track is not in the map!");
		return -1;
	}
	/* Forced-only-Modus (so1) VOR subtitleSelectTrack() setzen, damit
	 * exteplayer3 keine fruehen unforced PGS-Cues (t=0) vor so1 durchlaesst. */
	bool forced_only = isEmbeddedTrack(track)
			&& (track.pid == m_forced_only_pid || (same_track && m_forced_only_active));
	m_forced_only_pid = -1;
	if (forced_only != m_forced_only_active)
	{
		player->subtitleForcedOnly(forced_only);
		m_forced_only_active = forced_only;
	}

	if (isEmbeddedTrack(track))
	{
		eDebug("eServiceApp::enableSubtitles - track = %d (embedded)", track.pid);
		m_subtitle_pages = &m_embedded_subtitle_pages;
		/* Bei erneutem Aktivieren derselben Spur (z. B. restartSubtitle())
		 * bereits gepufferte Cues erhalten, statt sie zu verwerfen. */
		if (same_track && !m_embedded_subtitle_pages.empty())
		{
			my_subtitle_sync_timer->start(1, true);
		}
		else
		{
			if (m_subtitle_widget != user)
			{
				m_graphic_shown = false;
				m_pango_shown = false;
			}
			clearEmbeddedSubtitlePages(true);
			player->subtitleSelectTrack(track.pid);
			my_subtitle_sync_timer->start(1, true);
		}
	}
	else if (isExternalTrack(track))
	{
		eDebug("eServiceApp::enableSubtitles - track = %d (external)", track.pid);
		if (m_subtitle_widget != user)
		{
			m_graphic_shown = false;
			m_pango_shown = false;
		}
		clearEmbeddedSubtitlePages(true);
		subtitleStream s = m_subtitle_streams[track_pos];
		m_subtitle_pages = m_subtitle_manager.load(s.path);
		if (m_subtitle_pages != NULL)
		{
			my_subtitle_sync_timer->start(1, true);
		}
		else
		{
			eWarning("eServiceApp::enableSubtitles - cannot load external subtitles");
			return -1;
		}
	}
	else
	{
		eWarning("eServiceApp::enableSubtitles - not supported track page_number %d", track.page_number);
		return -1;
	}
	m_selected_subtitle_track = m_subtitle_tracks[track_pos];
	m_has_selected_subtitle_track = true;
	m_subtitle_widget = user;

	if (isEmbeddedTrack(track))
	{
		pullSubtitles();
	}

	return 0;
}

RESULT eServiceApp::disableSubtitles()
{
	eDebug("eServiceApp::disableSubtitles");
	my_subtitle_sync_timer->stop();
	m_prev_subtitle_message = NULL;
	clearEmbeddedSubtitlePages(false);
	m_subtitle_pages = NULL;
	m_has_selected_subtitle_track = false;
	m_reconnect_subtitle = false;
	if (m_subtitle_widget) m_subtitle_widget->destroy();
	m_subtitle_widget = 0;

	m_forced_only_pid = -1;
	if (m_forced_only_active)
	{
		player->subtitleForcedOnly(false);
		m_forced_only_active = false;
	}
	player->subtitleSelectTrack(-1);

	m_decoder_time_valid_state = 0;
	m_prev_decoder_time = -1;
	return 0;
}

/* "ger"/"deu" allein reicht nicht: manche Mux-Tools schreiben nur den
 * zweistelligen ISO-639-1-Code "de" in den Titel (z.B. "de_Forced",
 * "de-forced"). Nur exakte Treffer bzw. "de" mit Trenner/Klammer davor
 * und danach zaehlen, um Fehltreffer wie "Nederlands" oder "Sweden" zu
 * vermeiden. */
static bool matchesGermanIsoCode(const std::string &lower_name)
{
	const std::string needle = "de";
	size_t pos = 0;
	while ((pos = lower_name.find(needle, pos)) != std::string::npos)
	{
		bool left_ok = (pos == 0) || !isalpha((unsigned char)lower_name[pos - 1]);
		size_t right_idx = pos + needle.size();
		bool right_ok = (right_idx >= lower_name.size()) || !isalpha((unsigned char)lower_name[right_idx]);
		if (left_ok && right_ok)
		{
			return true;
		}
		pos += needle.size();
	}
	return false;
}

/* Externe Forced-Untertitel per Dateinamenskonvention erkennen. Plex/Kodi/
 * Bazarr legen heruntergeladene Forced-Untertitel nach dem Schema
 * "<Film>.[Sprachcode.]forced.<ext>" ab (z.B. "Film.de.forced.srt",
 * "Film.deu.forced.srt", oder ganz ohne Sprachcode "Film.forced.srt" bei
 * haendisch abgelegten Dateien), siehe Plex-Doku zu External Subtitles.
 * Bewusst nur exakte Suffixe, kein Fuzzy-Match, analog zum strikten
 * video_base-Abgleich weiter unten. Kombinierte Flags wie "de.sdh.forced"
 * werden bewusst nicht erkannt, seltener Fall. subtitle_base und video_base
 * kommen beide aus splitExtension() (nur die letzte Endung abgeschnitten,
 * der Rest inkl. evtl. ".de.forced" bleibt in subtitle_base stehen). */
static bool matchesExternalForcedSuffix(const std::string &video_base, const std::string &subtitle_base)
{
	if (subtitle_base.size() <= video_base.size()
			|| subtitle_base.compare(0, video_base.size(), video_base) != 0)
	{
		return false;
	}
	std::string suffix_lower = subtitle_base.substr(video_base.size());
	std::transform(suffix_lower.begin(), suffix_lower.end(), suffix_lower.begin(), ::tolower);
	static const char * const suffixes[] = { ".forced", ".de.forced", ".deu.forced", ".ger.forced" };
	for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i)
	{
		if (suffix_lower == suffixes[i])
		{
			return true;
		}
	}
	return false;
}

RESULT eServiceApp::getCachedSubtitle(struct SubtitleTrack &track)
{
	if (options->autoTurnOnSubtitles == SUBTITLE_AUTO_OFF)
	{
		eDebug("eServiceApp::getCachedSubtitle - auto-turning disabled in config");
		return -1;
	}
	std::vector<struct SubtitleTrack> tracks;
	if (getSubtitleList(tracks) < 0 || tracks.empty())
	{
		eDebug("eServiceApp::getCachedSubtitle - no subtitles available");
		return -1;
	}

	std::vector<struct SubtitleTrack> embedded_tracks;
	std::vector<struct SubtitleTrack> external_tracks;
	std::remove_copy_if(tracks.begin(), tracks.end(), std::back_inserter(embedded_tracks), isExternalTrack);
	std::remove_copy_if(tracks.begin(), tracks.end(), std::back_inserter(external_tracks), isEmbeddedTrack);

	if (options->autoTurnOnSubtitles == SUBTITLE_AUTO_FORCED)
	{
		/* Nur gezielt eine eingebettete deutsche "Forced"-Spur aktivieren
		 * (z.B. VLCs "German (Forced)": blendet nur bei fremdsprachigen
		 * Passagen etwas ein). Nie die volle Dialog-Untertitelspur waehlen,
		 * sonst wuerde bei jedem Film ungewollt der komplette Dialog
		 * eingeblendet. */
		for (std::vector<struct SubtitleTrack>::iterator it = embedded_tracks.begin(); it != embedded_tracks.end(); ++it)
		{
			ssize_t pos = getTrackPosition(*it);
			if (pos < 0 || (size_t)pos >= m_subtitle_streams.size())
			{
				continue;
			}
			const subtitleStream &stream = m_subtitle_streams[pos];
			if (!stream.is_forced)
			{
				continue;
			}
			std::string lang_lower(stream.language_code);
			std::transform(lang_lower.begin(), lang_lower.end(), lang_lower.begin(), ::tolower);
			if (lang_lower.find("ger") != std::string::npos || lang_lower.find("deu") != std::string::npos
					|| matchesGermanIsoCode(lang_lower))
			{
				track = *it;
				eDebug("eServiceApp::getCachedSubtitle - selected forced German embedded track");
				return 0;
			}
		}

		/* Keine eingebettete Forced-Spur gefunden - externe Dateien nach der
		 * Plex/Kodi/Bazarr-Namenskonvention pruefen (siehe
		 * matchesExternalForcedSuffix() oben). */
		std::string forced_video_base, forced_extension;
		splitExtension(m_ref.path, forced_video_base, forced_extension);
		for (std::vector<struct SubtitleTrack>::iterator it = external_tracks.begin(); it != external_tracks.end(); ++it)
		{
			ssize_t pos = getTrackPosition(*it);
			if (pos < 0 || (size_t)pos >= m_subtitle_streams.size())
			{
				continue;
			}
			std::string subtitle_base, subtitle_extension;
			splitExtension(m_subtitle_streams[pos].path, subtitle_base, subtitle_extension);
			if (matchesExternalForcedSuffix(forced_video_base, subtitle_base))
			{
				track = *it;
				eDebug("eServiceApp::getCachedSubtitle - selected forced external track by filename convention");
				return 0;
			}
		}

		/* Blu-ray-PGS-Spuren tragen Forced-Bilder oft innerhalb der normalen
		 * Vollspur (AV_SUBTITLE_FLAG_FORCED). Wenn exteplayer3 "forcedonly"
		 * meldet, deutsche PGS-Spur waehlen und per so1 filtern. */
		if (player->canSubtitleForcedOnly())
		{
			for (std::vector<struct SubtitleTrack>::iterator it = embedded_tracks.begin(); it != embedded_tracks.end(); ++it)
			{
				ssize_t pos = getTrackPosition(*it);
				if (pos < 0 || (size_t)pos >= m_subtitle_streams.size())
				{
					continue;
				}
				const subtitleStream &stream = m_subtitle_streams[pos];
				if (stream.description.find("PGS") == std::string::npos)
				{
					continue;
				}
				std::string lang_lower(stream.language_code);
				std::transform(lang_lower.begin(), lang_lower.end(), lang_lower.begin(), ::tolower);
				if (lang_lower.find("ger") != std::string::npos || lang_lower.find("deu") != std::string::npos
						|| matchesGermanIsoCode(lang_lower))
				{
					track = *it;
					m_forced_only_pid = it->pid;
					eDebug("eServiceApp::getCachedSubtitle - selected German PGS track with forced-only filter");
					return 0;
				}
			}
		}

		eDebug("eServiceApp::getCachedSubtitle - forced only mode, no matching forced track found");
		return -1;
	}

	// TODO consider language setting
	int ret = -1;
	bool select_embedded = (options->preferEmbeddedSubtitles || external_tracks.empty()) && !embedded_tracks.empty();
	if (!select_embedded)
	{
		struct SubtitleTrack tmp_track = *external_tracks.begin();
		subtitleStream tmp_stream = m_subtitle_streams[getTrackPosition(tmp_track)];
		std::string video_base, subtitle_base, extension;
		splitExtension(m_ref.path, video_base, extension);
		splitExtension(tmp_stream.path, subtitle_base, extension);
		if (video_base == subtitle_base)
		{
			track = tmp_track;
			ret = 0;
		}
		else
		{
			select_embedded = !embedded_tracks.empty();
		}
	}
	if (select_embedded)
	{
		track = *embedded_tracks.begin();
		ret = 0;
	}

	if (ret == 0)
	{
		if (options->preferEmbeddedSubtitles && isEmbeddedTrack(track))
			eDebug("eServiceApp::getCachedSubtitle - selected preferred embedded track");
		else if (options->preferEmbeddedSubtitles && !isEmbeddedTrack(track))
			eDebug("eServiceApp::getCachedSubtitle - selected embedded track");
		else if (!options->preferEmbeddedSubtitles && isExternalTrack(track))
			eDebug("eServiceApp::getCachedSubtitle - selected preferred external track");
		else if (!options->preferEmbeddedSubtitles && !isExternalTrack(track))
			eDebug("eServiceApp::getCachedSubtitle - selected external track");
	}
	else
	{
		eDebug("eServiceApp::getCachedSubtitle - no track selected, more than one external track found, name doesn't correspond to video file");
	}
	return ret;
}

RESULT eServiceApp::getSubtitleList(std::vector<struct SubtitleTrack> &subtitlelist)
{
	m_subtitle_tracks.clear();
	m_subtitle_streams.clear();
	int embedded_track_num = player->subtitleGetNumberOfTracks(500);
	eDebug("eServiceApp::getSubtitleList - found embedded tracks (%d)", embedded_track_num);
	int pid = 0;
	for (; pid < embedded_track_num; pid++)
	{
		subtitleStream s;
		if (player->subtitleGetTrackInfo(s, pid) == 0)
		{
			addEmbeddedTrack(subtitlelist, s, pid);
		}
	}
	std::string basename, extension;
	splitExtension(m_ref.path, basename, extension);
	std::string subtitle_path(basename + ".srt");

	std::string dirname, filename;
	splitPath(subtitle_path, dirname, filename);
	// TODO 
	//
	// - try to find out language code from filename if possible
	// - apply some sort of sorting which would add more relevant subtitles to beginning
	// of the list
	//
	// - probably whole thing should be moved to manager
	if (!access(subtitle_path.c_str(), F_OK))
	{
		addExternalTrack(subtitlelist, pid++, filename, subtitle_path);
	}
	std::vector<std::string> directories, files;
	if (listDir(dirname, &files, &directories) == 0)
	{
		std::vector<std::string>::const_iterator it;
		if ((std::find(directories.begin(), directories.end(), "Subs")) != directories.end())
		{
			std::vector<std::string> subsdir_files;
			if (listDir(dirname + "/Subs", &subsdir_files, NULL) == 0)
			{
				for (it = subsdir_files.begin(); it != subsdir_files.end(); it++)
				{
					splitExtension(*it, basename, extension);
					if (extension == ".srt")
					{
						addExternalTrack(subtitlelist, pid++, basename, dirname + "/Subs/" + *it);
					}
				}
			}
		}
		for (it = files.begin(); it != files.end(); it++)
		{
			splitExtension(*it, basename, extension);
			std::string path = dirname + "/" + *it;
			if (extension == ".srt" && subtitle_path != path)
			{
				addExternalTrack(subtitlelist, pid++, basename, path);
			}
		}
	}
	eDebug("eServiceApp::getSubtitleList - found external tracks (%d)", pid - embedded_track_num);
	return 0;
}

// __iSubservices
int eServiceApp::getNumberOfSubservices()
{
	if (options->HLSExplorer && !m_subservices_checked)
	{
		fillSubservices();
		m_subservices_checked = true;
	}
	eDebug("eServiceApp::getNumberOfSubservices - %zu", m_subserviceref_vec.size());
	return m_subserviceref_vec.size();
}

RESULT eServiceApp::getSubservice(eServiceReference &subservice, unsigned int n)
{
	eDebug("eServiceApp::getSubservice - %d", n);
	subservice = m_subserviceref_vec[n];
	return 0;
}

// __iServiceInformation
RESULT eServiceApp::getName(std::string& name)
{
	std::string title = m_ref.getName();
	if (title.empty())
	{
		name = Url(m_ref.path).url();
		size_t n = name.rfind('/');
		if (n != std::string::npos)
			name = name.substr(n + 1);
	}
	else
		name = title;
	return 0;
}

#ifdef HAVE_EPG
RESULT eServiceApp::getEvent(ePtr<eServiceEvent> &evt, int nownext)
{
	if (eEPGCache::getInstance())
	{
		eServiceReference ref;
		ref.flags = m_ref.flags;
		for (int i = 0; i < 8; ++i)
		{
			ref.data[i] = m_ref.getData(i);
		}
		ref.type = m_ref.getData(0);
		if (ref.type <= 0)
		{
			ref.type = eServiceFactoryApp::idServiceMP3;
		}

		// Directly lookup and write into Enigma2's output ePtr 'evt'.
		// No local ePtr variables are used, avoiding incompatible destructor/release calls in serviceapp.
		if (eEPGCache::getInstance()->lookupEventTime(ref, -1, evt, nownext) >= 0)
		{
			return 0;
		}
	}
	return -1;
}
#endif

int eServiceApp::getInfo(int w)
{
	switch (w)
	{
	case sServiceref: return resIsString;
	case sVideoHeight: return m_height;
	case sVideoWidth: return m_width;
	case sFrameRate: return m_framerate;
	case sProgressive: return m_progressive;
	case sVideoType:
	{
		/* exteplayer3 meldet den Codec nur per JSON ("v_c"), nicht ueber
		 * diese Standard-Enigma2-Schnittstelle - ohne diese Abbildung bleibt
		 * sVideoType dauerhaft resNA, egal was tatsaechlich laeuft. */
		videoStream v;
		if (!player->videoGetTrackInfo(v, 0))
		{
			return videoEncodingToVideoType(v.description);
		}
		return resNA;
	}
	case sIsMultichannel:
	{
		audioStream a;
		if (!player->audioGetCurrentTrackInfo(a) && a.channels > 0)
		{
			return a.channels > 2 ? 1 : 0;
		}
		return resNA;
	}
	case sUser+14:
		/* Kanalanzahl der aktuellen Tonspur als Zahl, analog zu sUser+13
		 * (Backend-Name) - fuer Plugins, die mehr als nur 2.0/5.1 brauchen. */
	{
		audioStream a;
		if (!player->audioGetCurrentTrackInfo(a) && a.channels > 0)
		{
			return a.channels;
		}
		return resNA;
	}
	case sAspect:
	{
		if (m_height <= 0 || m_width <= 0)
		{
			return -1;
		}
		float aspect = m_width/float(m_height);
		// according to wikipedia, widescreen is when width to height is greater then 1.37:1
		if (aspect > 1.37)
		{
			// WIDESCREEN values from ServiceInfo.py: 3, 4, 7, 8, 0xB, 0xC, 0xF, 0x10
			return 3;
		}
		else
		{
			// 4:3 values from ServiceInfo.py: 1, 2, 5, 6, 9, 0xA, 0xD, 0xE
			return 1;
		}
		return 2;
	}
	case sTagTitle:
	case sTagArtist:
	case sTagAlbum:
	case sTagTitleSortname:
	case sTagArtistSortname:
	case sTagAlbumSortname:
	case sTagDate:
	case sTagComposer:
	case sTagGenre:
	case sTagComment:
	case sTagExtendedComment:
	case sTagLocation:
	case sTagHomepage:
	case sTagDescription:
	case sTagVersion:
	case sTagISRC:
	case sTagOrganization:
	case sTagCopyright:
	case sTagCopyrightURI:
	case sTagContact:
	case sTagLicense:
	case sTagLicenseURI:
	case sTagCodec:
	case sTagAudioCodec:
	case sTagVideoCodec:
	case sTagEncoder:
	case sTagLanguageCode:
	case sTagKeywords:
	case sTagChannelMode:
	case sUser+12:
	case sUser+13:
		return resIsString;
	case sTagTrackGain:
	case sTagTrackPeak:
	case sTagAlbumGain:
	case sTagAlbumPeak:
	case sTagReferenceLevel:
	case sTagBeatsPerMinute:
	case sTagImage:
	case sTagPreviewImage:
	case sTagAttachment:
		return resIsPyObject;
	case sTagTrackNumber:
	case sTagTrackCount:
	case sTagAlbumVolumeNumber:
	case sTagAlbumVolumeCount:
	case sTagBitrate:
	case sTagNominalBitrate:
	case sTagMinimumBitrate:
	case sTagMaximumBitrate:
	case sTagSerial:
	case sTagEncoderVersion:
	case sTagCRC:
	case sBuffer:
	default:
		return resNA;
	}
	return 0;
}

std::string eServiceApp::getInfoString(int w)
{
	if ( Url(m_ref.path).url().find("://") != std::string::npos )
	{
		switch (w)
		{
		case sProvider:
			return "IPTV";
		case sServiceref:
		{
			eServiceReference ref;
			ref.type = m_ref.type;
			ref.flags = m_ref.flags;
			for (int i = 0; i < 8; ++i)
			{
				ref.data[i] = m_ref.getData(i);
			}
			return ref.toString();
		}
		default:
			break;
		}
	}
	if (w == sTagTitle)
		return m_meta_title;
	if (w == sTagArtist)
		return m_meta_artist;
	/* sTagVideoCodec/sTagAudioCodec/sTagChannelMode muessen VOR der
	 * folgenden Sperre behandelt werden - alle drei liegen im gesperrten
	 * Bereich (w < sUser && w > 26) und wuerden sonst immer "" liefern,
	 * egal was weiter unten im switch(w) stehen wuerde. */
	if (w == sTagVideoCodec)
	{
		videoStream v;
		if (!player->videoGetTrackInfo(v, 0))
		{
			return videoEncodingToReadable(v.description);
		}
		return "";
	}
	if (w == sTagAudioCodec)
	{
		audioStream a;
		if (!player->audioGetCurrentTrackInfo(a))
		{
			if (a.description == "A_IPCM" || a.description == "A_LPCM")
			{
				std::string readable = sourceCodecToReadable(a.source_codec);
				if (!readable.empty())
				{
					return readable;
				}
			}
			return audioEncodingToReadable(a.description);
		}
		return "";
	}
	if (w == sTagChannelMode)
	{
		audioStream a;
		if (!player->audioGetCurrentTrackInfo(a))
		{
			return formatAudioChannels(a.channels);
		}
		return "";
	}
	if (w < sUser && w > 26 )
		return "";
	switch(w)
	{
	case sUser+12:
	{
		errorMessage e;
		if (!player->getErrorMessage(e))
			return e.message;
		return "";
	}
	case sUser+13:
		// Backend-Name (exteplayer3/gstplayer). Dieser Key existiert nur
		// bei serviceapp - fragt ein Drittanbieter-Plugin das ueber den
		// nativen eServiceMP3 (Wiedergabemodul=Original) ab, bekommt es
		// stattdessen resNA zurueck (kein resIsString), woran sich
		// erkennen laesst, dass serviceapp gar nicht aktiv ist.
		return extplayer ? extplayer->getBackendName() : "";
	default:
		return "";
	}
	return "";
}




DEFINE_REF(eStaticServiceAppInfo);

RESULT eStaticServiceAppInfo::getName(const eServiceReference &ref, std::string &name)
{
	if ( ref.name.length() )
		name = ref.name;
	else
	{
		std::string base = Url(ref.path).url();
		size_t last = base.rfind('/');
		if (last != std::string::npos)
			name = base.substr(last+1);
		else
			name = base;
	}
	return 0;
}

// Liefert die reale Laufzeit einer Datei OHNE sie abzuspielen (z.B. fuer
// Movie-Wall-Ansichten von Drittanbieter-Plugins wie Advanced Event Library,
// die dafuer eigenstaendig iStaticServiceInformation::getLength() abfragen -
// unabhaengig vom .cuts-Resume-Mechanismus, der nur waehrend/nach aktiver
// Wiedergabe befuellt wird). Netzwerk-Streams bleiben unterstuetzt-NA (-1),
// gleiches Muster wie beim iCueSheet-Feature. Caching passiert komplett in
// ffprobe_get_duration_seconds() selbst (siehe ffprobe/ffprobe_length.cpp) -
// bewusst NICHT als Member dieser Klasse, siehe Kommentar in serviceapp.h.
int eStaticServiceAppInfo::getLength(const eServiceReference &ref)
{
	if (!g_probeMovieLengthEnabled)
		return -1;

	if (!isLocalFilePath(ref.path))
		return -1;

	return (int)ffprobe_get_duration_seconds(ref.path);
}

int eStaticServiceAppInfo::getInfo(const eServiceReference &ref, int w)
{
	switch (w)
	{
	case iServiceInformation::sTimeCreate:
		{
			struct stat64 s;
			if (stat64(ref.path.c_str(), &s) == 0)
			{
				return s.st_mtime;
			}
		}
		break;
	case iServiceInformation::sFileSize:
		{
			struct stat64 s;
			if (stat64(ref.path.c_str(), &s) == 0)
			{
				return s.st_size;
			}
		}
		break;
	}
	return iServiceInformation::resNA;
}

long long eStaticServiceAppInfo::getFileSize(const eServiceReference &ref)
{
	struct stat64 s;
	if (stat64(ref.path.c_str(), &s) == 0)
	{
		return s.st_size;
	}
	return 0;
}

RESULT eStaticServiceAppInfo::getEvent(const eServiceReference &ref, ePtr<eServiceEvent> &evt, time_t start_time)
{
#ifdef HAVE_EPG
	// VTi-Workaround (siehe Kommentar bei s_active_services oben): die "Jetzt"-Abfrage
	// (start_time==-1) liefert fuer den aktuell aktiv laufenden Stream kein Event, damit
	// VTis ServiceName.py den Sendernamen nicht faelschlich durch den Sendungstitel
	// ersetzt. Gezielte Zeitpunktabfragen und alle anderen Kanaele bleiben unberuehrt.
	// Per Setup-Option abschaltbar (default aus, siehe g_ServiceNameWorkaroundEnabled).
	if (g_ServiceNameWorkaroundEnabled && start_time == -1)
	{
		bool isActive = false;
		pthread_mutex_lock(&s_active_services_mutex);
		for (std::list<eServiceReference>::const_iterator it = s_active_services.begin(); it != s_active_services.end(); ++it)
		{
			if (activeServiceRefMatches(*it, ref))
			{
				isActive = true;
				break;
			}
		}
		pthread_mutex_unlock(&s_active_services_mutex);
		if (isActive)
		{
			SALOG("eStaticServiceAppInfo::getEvent - suppressed for actively playing ref=%s (VTi ServiceName.py workaround)", redactUrlForLog(ref.toString()).c_str());
			evt = 0;
			return -1;
		}
	}
	SALOG("eStaticServiceAppInfo::getEvent - ref=%s data0=%d start_time=%ld", redactUrlForLog(ref.toString()).c_str(), ref.getData(0), (long)start_time);
	if (Url(ref.path).url().find("://") != std::string::npos)
	{
		eServiceReference equivalentref;
		equivalentref.type = ref.type;
		equivalentref.flags = ref.flags;
		for (int i = 0; i < 8; ++i)
		{
			equivalentref.data[i] = ref.getData(i);
		}

		if (eEPGCache::getInstance())
		{
			equivalentref.type = ref.getData(0);
			int ret1 = (equivalentref.type > 0) ? eEPGCache::getInstance()->lookupEventTime(equivalentref, start_time, evt) : -2;
			SALOG("eStaticServiceAppInfo::getEvent - getData(0) branch: type=%d ret=%d", equivalentref.type, ret1);
			if (equivalentref.type > 0 && ret1 >= 0)
			{
				SALOG("eStaticServiceAppInfo::getEvent - FOUND via getData(0), evt_valid=%d", (bool)evt);
				return 0;
			}

			equivalentref.type = eServiceFactoryApp::idServiceMP3;
			int ret2 = eEPGCache::getInstance()->lookupEventTime(equivalentref, start_time, evt);
			SALOG("eStaticServiceAppInfo::getEvent - idServiceMP3 fallback branch: ret=%d", ret2);
			if (ret2 >= 0)
			{
				SALOG("eStaticServiceAppInfo::getEvent - FOUND via idServiceMP3 fallback, evt_valid=%d", (bool)evt);
				return 0;
			}
		}
	}
	else if (!ref.path.empty())
	{
		// Lokale Datei: Enigma2s eigene Services (z.B. eStaticServiceDVBPVRInformation
		// fuer DVB-Aufnahmen) lesen hier wahlweise eine neben der Datei liegende
		// .eit-Datei ein. Dieser Fallback fehlte bisher komplett, wodurch z.B. per
		// Mediathek-Plugin heruntergeladene Dateien mit beigelegter .eit keine
		// Beschreibung in der Filmliste zeigten.
		//
		// WICHTIG: Hier darf NIE selbst "new eServiceEvent" aufgerufen werden. Der
		// DECLARE_REF-Platzhalter fuer VTis echten pthread_mutex_t (siehe object.h)
		// bleibt dabei uninitialisiert, da eServiceEvent keinen eigenen Konstruktor
		// hat und der von GCC in serviceapp.so generierte Default-Konstruktor den
		// rohen char-Puffer nicht nullt. Ruft dann eServiceEvent::AddRef() (laeuft
		// in der echten enigma2-Binary) pthread_mutex_lock() auf Speichermuell auf,
		// blockiert das dauerhaft und friert den kompletten Hauptthread/WebIF ein
		// (per gdb-Backtrace bis auf den Maschinenbefehl nachgewiesen). Statt-
		// dessen wird an Enigma2s eigene DVB-PVR-Info-Klasse delegiert, die ihre
		// eServiceEvent-Instanz komplett innerhalb der echten Binary erzeugt,
		// serviceapp.so fasst dabei nur den zurueckgegebenen ePtr<> an.
		std::string base = ref.path;
		size_t slash = base.find_last_of('/');
		size_t dot = base.find_last_of('.');
		if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
			base.resize(dot);

		struct stat eitStat;
		if (stat((base + ".eit").c_str(), &eitStat) == 0 && S_ISREG(eitStat.st_mode))
		{
			eServiceReference dvbref;
			dvbref.type = eServiceReference::idDVB;
			dvbref.path = base + ".ts";

			ePtr<eServiceCenter> sc;
			if (!eServiceCenter::getPrivInstance(sc) && sc)
			{
				ePtr<iStaticServiceInformation> info;
				if (!sc->info(dvbref, info) && info)
				{
					if (!info->getEvent(dvbref, evt, start_time) && evt)
					{
						SALOG("eStaticServiceAppInfo::getEvent - FOUND via local .eit file (delegiert an DVB-PVR-Info) %s", dvbref.path.c_str());
						return 0;
					}
				}
			}
		}
	}
	SALOG("eStaticServiceAppInfo::getEvent - NOT FOUND, returning -1");
	evt = 0;
#endif
	return -1;
}


DEFINE_REF(eServiceFactoryApp)

eServiceFactoryApp::eServiceFactoryApp()
{
	ePtr<eServiceCenter> sc;

	eServiceCenter::getPrivInstance(sc);
	if (sc)
	{
		std::list<std::string> extensions;
		extensions.push_back("dts");
		extensions.push_back("mp2");
		extensions.push_back("mp3");
		extensions.push_back("ogg");
		extensions.push_back("ogm");
		extensions.push_back("ogv");
		extensions.push_back("mpg");
		extensions.push_back("vob");
		extensions.push_back("wav");
		extensions.push_back("wave");
		extensions.push_back("m4v");
		extensions.push_back("mkv");
		extensions.push_back("avi");
		extensions.push_back("divx");
		extensions.push_back("dat");
		extensions.push_back("flac");
		extensions.push_back("flv");
		extensions.push_back("mp4");
		extensions.push_back("mov");
		extensions.push_back("m4a");
		extensions.push_back("3gp");
		extensions.push_back("3g2");
		extensions.push_back("asf");
		extensions.push_back("wmv");
		extensions.push_back("wma");
		extensions.push_back("stream");
		if (gReplaceServiceMP3)
		{
			sc->removeServiceFactory(eServiceFactoryApp::idServiceMP3);
			sc->addServiceFactory(eServiceFactoryApp::idServiceMP3, this, extensions);

			sc->removeServiceFactory(eServiceFactoryApp::idServiceM2TS);
			std::list<std::string> m2ts_extensions;
			m2ts_extensions.push_back("m2ts");
			m2ts_extensions.push_back("mts");
			sc->addServiceFactory(eServiceFactoryApp::idServiceM2TS, this, m2ts_extensions);
		}
		extensions.clear();
		sc->addServiceFactory(eServiceFactoryApp::idServiceGstPlayer, this, extensions);
		sc->addServiceFactory(eServiceFactoryApp::idServiceExtEplayer3, this, extensions);
		
	}
	m_service_info = new eStaticServiceAppInfo();
}

eServiceFactoryApp::~eServiceFactoryApp()
{
	ePtr<eServiceCenter> sc;

	eServiceCenter::getPrivInstance(sc);
	if (sc)
	{
		if (gReplaceServiceMP3)
		{
			sc->removeServiceFactory(eServiceFactoryApp::idServiceMP3);
			sc->removeServiceFactory(eServiceFactoryApp::idServiceM2TS);
		}
		sc->removeServiceFactory(eServiceFactoryApp::idServiceGstPlayer);
		sc->removeServiceFactory(eServiceFactoryApp::idServiceExtEplayer3);
	}
	
}


eAutoInitPtr<eServiceFactoryApp> init_eServiceFactoryApp(eAutoInitNumbers::service+1, "eServiceFactoryApp");


static PyObject *
use_user_settings(PyObject *self, PyObject *args)
{
	g_useUserSettings = true;
	Py_RETURN_NONE;
}

static PyObject *
servicemp3_exteplayer3_enable(PyObject *self, PyObject *args)
{
	g_playerServiceMP3 = EXTEPLAYER3;
	Py_RETURN_NONE;
}

static PyObject *
servicemp3_gstplayer_enable(PyObject *self, PyObject *args)
{
	g_playerServiceMP3 = GSTPLAYER;
	Py_RETURN_NONE;
}


static PyObject *
gstplayer_set_setting(PyObject *self, PyObject *args)
{
	bool ret = true;

	int settingId;
	char *audioSink, *videoSink;
	bool subtitlesEnable; 
	long bufferSize, bufferDuration;

	if (!PyArg_ParseTuple(args, "issbll", &settingId, &videoSink, &audioSink, &subtitlesEnable, &bufferSize, &bufferDuration))
		return NULL;
	
	GstPlayerOptions *options = NULL;
	switch (settingId)
	{
		case OPTIONS_SERVICEGSTPLAYER:
			options = &g_GstPlayerOptionsServiceGst;
			eDebug("[gstplayer_set_setting] setting servicegstplayer options");
			break;
		case OPTIONS_SERVICEMP3:
			options = &g_GstPlayerOptionsServiceMP3;
			eDebug("[gstplayer_set_setting] setting servicemp3 options");
			break;
		case OPTIONS_USER:
			options = &g_GstPlayerOptionsUser;
			eDebug("[gstplayer_set_setting] setting user options");
			break;
		default:
			eWarning("[gstplayer_set_setting] option '%d' is not known, cannot be set!", settingId);
			ret = false;
			break;
	}
	if (options != NULL)
	{
		options->videoSink = videoSink;
		options->audioSink = audioSink;
		options->subtitleEnabled = subtitlesEnable;
		options->bufferSize = bufferSize;
		options->bufferDuration = bufferDuration;
	}
	return Py_BuildValue("b", ret);
}

static PyObject *
exteplayer3_set_setting(PyObject *self, PyObject *args)
{
	bool ret = true;

	int settingId;
	bool aacSwDecoding;
	bool dtsSwDecoding;
	bool wmaSwDecoding;
	bool downmix;
	bool lpcmInjection;
	int hlsQualityMode = 0;
	bool hlsAudioDefaultOnly = false;
	/* Sentinel statt bool-Default: unterscheidet "Aufrufer hat den Parameter
	   weggelassen" von "Aufrufer hat ihn explizit auf False gesetzt". Aeltere/
	   fremde Plugins, die diese optionalen Parameter nicht kennen, wuerden
	   sonst bei jedem Aufruf ungewollt debugLoggingEnabled/pcmAudioExportEnabled
	   hart auf false zuruecksetzen. */
	char debugLoggingParam = -1;
	char pcmAudioExportParam = -1;
	char liveSyncParam = -1;
	int dtsTranscodingParam = -1;
	int truehdTranscodingParam = -1;
	char aacHeTranscodingParam = -1;

	if (!PyArg_ParseTuple(args, "ibbbbb|ibbbbiib", &settingId, &aacSwDecoding, &dtsSwDecoding, &wmaSwDecoding, &lpcmInjection, &downmix, &hlsQualityMode, &hlsAudioDefaultOnly, &debugLoggingParam, &pcmAudioExportParam, &liveSyncParam, &dtsTranscodingParam, &truehdTranscodingParam, &aacHeTranscodingParam))
		return NULL;

	ExtEplayer3Options *options = NULL;
	switch (settingId)
	{
		case OPTIONS_SERVICEEXTEPLAYER3:
			options = &g_ExtEplayer3OptionsServiceExt3;
			eDebug("[exteplayer3_set_setting] setting serviceextplayer3 options");
			break;
		case OPTIONS_SERVICEMP3:
			options = &g_ExtEplayer3OptionsServiceMP3;
			eDebug("[exteplayer3_set_setting] setting servicemp3 options");
			break;
		case OPTIONS_USER:
			options = &g_ExtEplayer3OptionsUser;
			eDebug("[exteplayer3_set_setting] setting user options");
			break;
		default:
			eWarning("[exteplayer3_set_setting] option '%d' is not known, cannot be set!", settingId);
			ret = false;
			break;
	}
	eDebug("[exteplayer3_set_setting] options ptr = %p", options);
	if (options != NULL)
	{
		options->aacSwDecoding = aacSwDecoding;
		options->dtsSwDecoding = dtsSwDecoding;
		options->wmaSwDecoding = wmaSwDecoding;
		options->lpcmInjection = lpcmInjection;
		options->downmix = downmix;
		options->hlsQualityMode = hlsQualityMode;
		options->hlsAudioDefaultOnly = hlsAudioDefaultOnly;
		if (debugLoggingParam != -1)
			options->debugLoggingEnabled = (debugLoggingParam != 0);
		if (pcmAudioExportParam != -1)
			options->pcmAudioExportEnabled = (pcmAudioExportParam != 0);
		if (liveSyncParam != -1)
			options->liveSyncEnabled = (liveSyncParam != 0);
		if (dtsTranscodingParam != -1)
			options->dtsTranscoding = dtsTranscodingParam;
		if (truehdTranscodingParam != -1)
			options->truehdTranscoding = truehdTranscodingParam;
		if (aacHeTranscodingParam != -1)
			options->aacHeTranscoding = (aacHeTranscodingParam != 0);
	}
	return Py_BuildValue("b", ret);
}

static PyObject *
serviceapp_set_setting(PyObject *self, PyObject *args)
{
	bool ret = true;

	/* int statt bool: 0=Off, 1=Forced only, 2=All (siehe SUBTITLE_AUTO_*
	   in serviceapp.h). "i" statt "b" im Format-String bleibt abwaerts-
	   kompatibel zu alten Aufrufen mit True/False (int(False)==0, int(True)==1). */
	int autoTurnOnSubtitles;
	int settingId;
	bool HLSExplorer;
	bool autoSelectStream;
	int32_t connectionSpeedInKb;
	bool HLSAudioFilter;
	/* Sentinel statt bool-Default, siehe Kommentar in exteplayer3_set_setting():
	   nur bei explizit mitgegebenem Parameter ueberschreiben, sonst bleibt der
	   bestehende Zustand unangetastet (fremde Plugins ohne Kenntnis dieses
	   Parameters duerfen das Logging nicht mehr ungewollt abschalten). */
	char debugLoggingParam = -1;
	char probeMovieLengthParam = -1;
	char servicenameWorkaroundParam = -1;

	if (!PyArg_ParseTuple(args, "ibbIib|bbb", &settingId, &HLSExplorer, &autoSelectStream, &connectionSpeedInKb, &autoTurnOnSubtitles, &HLSAudioFilter, &debugLoggingParam, &probeMovieLengthParam, &servicenameWorkaroundParam))
		return NULL;

	/* Process-wide, not per-options-struct: applies regardless of which settingId
	   was pushed, takes effect immediately (no Enigma2 restart) since eDebug()/eLog()
	   and SALOG()/M3ULOG() check these globals fresh on every call. */
	if (debugLoggingParam != -1)
	{
		g_debugLoggingEnabled = (debugLoggingParam != 0);
		debugLvl = g_debugLoggingEnabled ? 4 /* lvlDebug */ : 2 /* lvlWarning */;
	}
	if (probeMovieLengthParam != -1)
		g_probeMovieLengthEnabled = (probeMovieLengthParam != 0);
	if (servicenameWorkaroundParam != -1)
		g_ServiceNameWorkaroundEnabled = (servicenameWorkaroundParam != 0);

	eServiceAppOptions *options = NULL;
	switch (settingId)
	{
		case OPTIONS_SERVICEEXTEPLAYER3:
			options = &g_ServiceAppOptionsServiceExt3;
			eDebug("[serviceapp_set_setting] setting serviceexteplayer3 options");
			break;
		case OPTIONS_SERVICEGSTPLAYER:
			options = &g_ServiceAppOptionsServiceGst;
			eDebug("[serviceapp_set_setting] setting servicegstplayer options");
			break;
		case OPTIONS_SERVICEMP3:
			options = &g_ServiceAppOptionsServiceMP3;
			eDebug("[serviceapp_set_setting] setting servicemp3 options");
			break;
		case OPTIONS_USER:
			options = &g_ServiceAppOptionsUser;
			eDebug("[serviceapp_set_setting] setting user options");
			break;
		default:
			eWarning("[serviceapp_set_setting] option '%d' is not known, cannot be set!", settingId);
			ret = false;
			break;
	}
	eDebug("[serviceapp_set_setting] options ptr = %p", options);
	if (options != NULL)
	{
		options->autoTurnOnSubtitles = autoTurnOnSubtitles;
		options->HLSExplorer = HLSExplorer;
		options->autoSelectStream = autoSelectStream;
		options->connectionSpeedInKb = connectionSpeedInKb;
		options->HLSAudioFilter = HLSAudioFilter;
	}
	return Py_BuildValue("b", ret);
}



static PyMethodDef serviceappMethods[] = {
	{"use_user_settings", use_user_settings, METH_NOARGS,
	 "user settings will be used for creation of player"},
	{"servicemp3_exteplayer3_enable", servicemp3_exteplayer3_enable, METH_NOARGS,
	 "use ffmpeg based extplayer3, when servicemp3 is replaced by serviceapp"},
	{"servicemp3_gstplayer_enable", servicemp3_gstplayer_enable, METH_NOARGS,
	 "use gstreamer based player, when servicemp3 is replaced by serviceapp"},
	{"gstplayer_set_setting", gstplayer_set_setting, METH_VARARGS,
	 "set gstreamer player settings (setting_id, videoSink, audioSink, subtitlesEnabled, bufferSize, bufferDuration\n\n"
	 " setting_id - (0 - servicemp3, 1 - servicegst, 2 - serviceextep3, 3 - user)\n"
	 " videoSink - (dvbvideosink, dvbvideosinkexp, ...)\n"
	 " audioSink - (dvbaudiosink, dvbaudiosinkexp, ...)\n"
	 " subtitleEnable - (True, False)\n"
	 " bufferSize - in kilobytes\n"
	 " bufferDuration - in seconds\n"
	},
	{"exteplayer3_set_setting", exteplayer3_set_setting, METH_VARARGS,
	 "set exteplayer3 settings (setting_id, aacSwDecoding, dtsSwDecoding, wmaSwDecoding, lpcmInjection, downmix, hlsQualityMode, hlsAudioDefaultOnly\n\n"
	 " setting_id - (0 - servicemp3, 1 - servicegst, 2 - serviceextep3, 3 - user)\n"
	 " aacSwDecoding - (True, False)\n"
	 " dtsSwDecoding - (True, False)\n"
	 " wmaSwDecoding - (True, False)\n"
	 " lpcmInjection - (True, False)\n"
	 " downmix - (True, False)\n"
	 " hlsQualityMode - optional, (0 - auto, 1 - lowest, 2 - highest), default 0\n"
	 " hlsAudioDefaultOnly - optional, (True, False), default False\n"
	 " debugLoggingEnabled - optional, (True, False), default False\n"
	 " pcmAudioExportEnabled - optional, (True, False), default False - writes decoded PCM audio to /tmp/exteplayer3_pcm_audio.fifo for third-party plugins, forces software decoding (CPU cost)\n"
	 " liveSyncEnabled - optional, (True, False), default False - holds the picture briefly at the start of a live stream until enough audio is buffered, against receivers dropping late audio; also keeps watching the buffer during playback\n"
	 " dtsTranscoding - optional, (0 - off, 1 - AC-3, 2 - E-AC-3), default 0\n"
	 " truehdTranscoding - optional, (0 - off, 1 - AC-3, 2 - E-AC-3), default 0\n"
	 " aacHeTranscoding - optional, (True, False), default False - transcode HE-AAC to AAC-LC\n"
	},
	{"serviceapp_set_setting", serviceapp_set_setting, METH_VARARGS,
	 "set serviceapp settings (setting_id, HLSExplorer, autoSelectStream, connectionSpeedInKb, autoTurnOnSubtitles\n\n"
	 " setting_id - (0 - servicemp3, 1 - servicegst, 2 - serviceextep3, 3 - user)\n"
	 " HLSExplorer - defines if HLS explorer will be used to retrieve streams from HLS master playlist (True, False))\n"
	 " autoSelectStream - if there are more streams available, it defines if stream will be auto-selected according to connectionSpeedInKb (True, False)\n"
	 " connectionSpeedInKb - defines bitrate in kilobits/s according to which will be selected stream from playlist <0, max(int32_t)>\n"
	 " autoTurnOnSubtitles - auto turn on subtitles if available (0=Off, 1=Forced only, 2=All; True/False bleiben als 1/0 kompatibel)\n"
	 " debugLoggingEnabled - optional, (True, False), default False (process-wide, not per setting_id)\n"
	 " probeMovieLengthEnabled - optional, (True, False), default True (process-wide, not per setting_id) - requires debugLoggingEnabled to be passed too (varargs order)\n"
	 " servicenameWorkaroundEnabled - optional, (True, False), default False (process-wide, not per setting_id) - requires debugLoggingEnabled and probeMovieLengthEnabled to be passed too (varargs order); suppresses eStaticServiceAppInfo::getEvent() for the actively playing service on the \"now\" query, working around a VTi ServiceName.py display bug (correct channel name instead of event title) at the cost of a missing \"now playing\" entry for that one service in channel lists\n"
	},
	 {NULL,NULL,0,NULL}
};

#ifdef __mips__
static void pre_fault_bss(void) {
	volatile char *p;
	p = (volatile char *)&g_ExtEplayer3OptionsServiceMP3; *p = *p;
	p = (volatile char *)&g_ExtEplayer3OptionsServiceExt3; *p = *p;
	p = (volatile char *)&g_ExtEplayer3OptionsUser; *p = *p;
	p = (volatile char *)&g_ServiceAppOptionsServiceMP3; *p = *p;
	p = (volatile char *)&g_ServiceAppOptionsServiceExt3; *p = *p;
	p = (volatile char *)&g_ServiceAppOptionsServiceGst; *p = *p;
	p = (volatile char *)&g_ServiceAppOptionsUser; *p = *p;
	p = (volatile char *)&g_GstPlayerOptionsServiceMP3; *p = *p;
	p = (volatile char *)&g_GstPlayerOptionsServiceGst; *p = *p;
	p = (volatile char *)&g_GstPlayerOptionsUser; *p = *p;
	/* g_debugLoggingEnabled/debugLvl are new process-wide globals first written by
	   serviceapp_set_setting() at runtime - same lazy-BSS-fault-under-reentrant-
	   signal-handler risk as the options structs above (see mips/MIPS_HEISENBUG.md).
	   Must be pre-faulted here too, before Python can ever call the setter. */
	p = (volatile char *)&g_debugLoggingEnabled; *p = *p;
	p = (volatile char *)&debugLvl; *p = *p;
	p = (volatile char *)&g_probeMovieLengthEnabled; *p = *p;
	p = (volatile char *)&g_ServiceNameWorkaroundEnabled; *p = *p;
}
#endif

PyMODINIT_FUNC
initserviceapp(void)
{
#ifdef __mips__
	pre_fault_bss();
#endif
	PyObject *m = Py_InitModule("serviceapp", serviceappMethods);
	if (m)
	{
		PyModule_AddStringConstant(m, "__version__", "vti005-hls1");
	}

	SSL_load_error_strings();
	SSL_library_init();
}
