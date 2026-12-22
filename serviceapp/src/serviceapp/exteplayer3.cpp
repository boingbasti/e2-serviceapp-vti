#include <sstream>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#include <lib/base/eerror.h>
#include "exteplayer3.h"

static const char *const EXT3_COVER_FILE = "/tmp/.id3coverart";

static bool exteplayer3SupportsCover()
{
	struct stat st;
	if (stat("/usr/bin/exteplayer3", &st) != 0)
		return false;
	static bool cached = false;
	static bool result = false;
	static time_t cached_mtime = 0;
	static off_t cached_size = 0;
	if (cached && cached_mtime == st.st_mtime && cached_size == st.st_size)
		return result;
	cached = true;
	cached_mtime = st.st_mtime;
	cached_size = st.st_size;
	result = false;
	FILE *fp = popen("/usr/bin/exteplayer3 2>&1", "r");
	if (fp)
	{
		char line[512];
		if (fgets(line, sizeof(line), fp) && strstr(line, "\"cover\":1"))
			result = true;
		pclose(fp);
	}
	return result;
}

static void clearGraphicSubDir(const std::string &dir, bool remove)
{
	DIR *d = opendir(dir.c_str());
	if (d)
	{
		struct dirent *e;
		while ((e = readdir(d)) != NULL)
		{
			std::string n(e->d_name);
			if (n == "." || n == "..")
				continue;
			unlink((dir + "/" + n).c_str());
		}
		closedir(d);
	}
	if (remove)
		rmdir(dir.c_str());
}

ExtEplayer3::~ExtEplayer3()
{
	removeGraphicSubDir();
	removeCoverFile();
}

void ExtEplayer3::removeGraphicSubDir()
{
	if (!mGraphicSubDir.empty())
		clearGraphicSubDir(mGraphicSubDir, true);
}

void ExtEplayer3::removeCoverFile()
{
	if (mCoverWritten)
	{
		unlink(EXT3_COVER_FILE);
		mCoverWritten = false;
	}
}

extern bool g_debugLoggingEnabled;
#define SALOG(fmt, ...) do { \
    if (g_debugLoggingEnabled) { \
        FILE *_f = fopen("/tmp/serviceapp.log", "a"); \
        if (_f) { fprintf(_f, "[serviceapp] " fmt "\n", ##__VA_ARGS__); fclose(_f); } \
    } \
} while(0)


std::vector<std::string> ExtEplayer3::buildCommand()
{
	// TODO add all options
	std::vector<std::string> args;
	args.push_back("exteplayer3");
	size_t pos = mPath.find("&suburi=");
	if (pos != std::string::npos)
	{
		args.push_back(mPath.substr(0, pos));
		args.push_back("-x");
		args.push_back(mPath.substr(pos + 8));
	}
	else
	{
		args.push_back(mPath);
	}
	std::map<std::string,std::string>::const_iterator i(mHeaders.find("User-Agent"));
	if (i != mHeaders.end())
	{
		args.push_back("-u");
		args.push_back(i->second);
	}
	std::string headersStr;
	for (std::map<std::string,std::string>::const_iterator i(mHeaders.begin()); i != mHeaders.end(); i++)
	{
		if (i->first.compare("User-Agent") == 0 || i->first.compare(0, 5, "sapp_") == 0)
			continue;
		headersStr +=  i->first + ": " + i->second + "\r\n";
	}
	if (!headersStr.empty())
	{
		SALOG("exteplayer3 headers: %s", headersStr.c_str());
		args.push_back("-h");
		args.push_back(headersStr);
	}
	/* Bei einem per Live-Reconnect neu verbundenen HTTP(S)-Stream darf FFmpeg
	 * selbst nachverbinden (nicht beim ersten Start, sonst startet ein VOD ohne
	 * Laengenangabe am Ende wieder von vorn). */
	if (mLiveStream && (mPath.compare(0, 7, "http://") == 0 || mPath.compare(0, 8, "https://") == 0))
	{
		args.push_back("-f");
		args.push_back("reconnect_streamed=1");
		args.push_back("-f");
		args.push_back("reconnect_delay_max=15");
	}
	if (!mCencKeys.key.empty())
	{
		args.push_back("-5");
		args.push_back(mCencKeys.key);
		args.push_back("-f");
		args.push_back("decryption_key=" + mCencKeys.key);
	}
	if (!mCencKeys.video_key.empty())
	{
		args.push_back("-6");
		args.push_back(mCencKeys.video_key);
	}
	if (!mCencKeys.audio_key.empty())
	{
		args.push_back("-7");
		args.push_back(mCencKeys.audio_key);
	}
	if (mPlayerOptions.aacSwDecoding)
	{
		/* -a erwartet zwingend einen numerischen Wert (getopt-Optstring "a:").
		 * Ohne Wert frisst getopt das naechste argv-Element (z.B. "-d") als
		 * optarg fuer -a, wodurch dieses Flag nie als eigenes Flag ankommt.
		 * 3 = Bit 0 (AAC) + Bit 1 (AAC_LATM), beide Software-Decoder-Pfade an.
		 */
		args.push_back("-a");
		args.push_back("3");
	}
	if (mPlayerOptions.dtsSwDecoding)
		args.push_back("-d");
	if (mPlayerOptions.wmaSwDecoding)
		args.push_back("-w");
	if (mPlayerOptions.lpcmInjection)
		args.push_back("-l");
	if (mPlayerOptions.downmix)
		args.push_back("-s");
	if (mPlayerOptions.hlsQualityMode != 0)
	{
		args.push_back("-Q");
		std::stringstream sstm;
		sstm << mPlayerOptions.hlsQualityMode;
		args.push_back(sstm.str());
	}
	if (mPlayerOptions.hlsAudioDefaultOnly)
	{
		args.push_back("-D");
		args.push_back("1");
	}
	if (mPlayerOptions.debugLoggingEnabled)
	{
		args.push_back("-g");
		args.push_back("1");
	}
	if (mPlayerOptions.pcmAudioExportEnabled)
		args.push_back("-K");
	if (mPlayerOptions.liveSyncEnabled)
		args.push_back("-y");
	if (mPlayerOptions.dtsTranscoding == 1)
		args.push_back("--dts-ac3");
	else if (mPlayerOptions.dtsTranscoding == 2)
		args.push_back("--dts-eac3");
	if (mPlayerOptions.truehdTranscoding == 1)
		args.push_back("--truehd-ac3");
	else if (mPlayerOptions.truehdTranscoding == 2)
		args.push_back("--truehd-eac3");
	if (mPlayerOptions.aacHeTranscoding)
		args.push_back("--heaac-aaclc");

	bool isLocalPath = (!mPath.empty() && mPath[0] == '/') ||
	                   mPath.compare(0, 7, "file://") == 0;
	if (isLocalPath && exteplayer3SupportsCover())
	{
		args.push_back("--cover");
		args.push_back(EXT3_COVER_FILE);
	}

	if (mGraphicSubDir.empty())
	{
		static unsigned int instance = 0;
		std::ostringstream dir;
		dir << EXT3_GRAPHIC_SUB_DIR << "/" << ++instance;
		mGraphicSubDir = dir.str();
	}
	mkdir(EXT3_GRAPHIC_SUB_DIR, 0755);
	mkdir(mGraphicSubDir.c_str(), 0755);
	clearGraphicSubDir(mGraphicSubDir, false);
	args.push_back("-G");
	args.push_back(mGraphicSubDir);
	{
		std::ostringstream w, h;
		w << EXT3_GRAPHIC_SUB_WIDTH;
		h << EXT3_GRAPHIC_SUB_HEIGHT;
		args.push_back("-W");
		args.push_back(w.str());
		args.push_back("-H");
		args.push_back(h.str());
	}
	return args;
}
int ExtEplayer3::start(eMainloop *context)
{
	mCoverWritten = false;
	unlink(EXT3_COVER_FILE);
	return processStart(context);
}


int ExtEplayer3::sendStop(){ return processSend(std::string("q\n"));}
int ExtEplayer3::sendForceStop(){ processKill(); return 0;}
int ExtEplayer3::sendPause(){ return processSend(std::string("p\n"));}
int ExtEplayer3::sendResume(){ return processSend(std::string("c\n"));}
int ExtEplayer3::sendFastForward(int speed)
{
	std::stringstream sstm;
	if (speed < 0)
		sstm << "b" << -speed << std::endl;
	else
		sstm << "f" << speed << std::endl;
	return processSend(sstm.str());
}
int ExtEplayer3::sendUpdateLength(){ return processSend(std::string("l\n"));}
int ExtEplayer3::sendUpdatePosition(){ return processSend(std::string("j\n"));}
int ExtEplayer3::sendUpdateAudioTracksList(){ return processSend(std::string("al\n"));}
int ExtEplayer3::sendUpdateAudioTrackCurrent(){ return processSend(std::string("ac\n"));}

int ExtEplayer3::sendAudioSelectTrack(int trackId)
{
	std::stringstream sstm;
	sstm << "a" << trackId << std::endl;
	return processSend(sstm.str());
}

int ExtEplayer3::sendUpdateSubtitleTracksList(){ return processSend(std::string("sl\n"));}
int ExtEplayer3::sendUpdateSubtitleTrackCurrent(){ return processSend(std::string("sc\n"));}

int ExtEplayer3::sendSubtitleSelectTrack(int trackId)
{
	std::stringstream sstm;
	sstm << "s" << trackId << std::endl;
	return processSend(sstm.str());
}

int ExtEplayer3::sendSubtitleForcedOnly(bool on)
{
	if (!mCanForcedOnly)
		return -1;
	return processSend(std::string(on ? "so1\n" : "so0\n"));
}

int ExtEplayer3::sendAudioChannel(int channel)
{
	if (!mCanSelectChannel || channel < 0 || channel > 2)
		return -1;
	std::stringstream sstm;
	sstm << "am" << channel << std::endl;
	return processSend(sstm.str());
}

int ExtEplayer3::sendSeekTo(int seconds)
{
	std::stringstream sstm;
	sstm << "gc" << seconds << std::endl;
	return processSend(sstm.str());
}

int ExtEplayer3::sendSeekToMs(int mseconds)
{
	if (!mSeekMs)
		return sendSeekTo(mseconds / 1000);
	if (mseconds < 0)
		mseconds = 0;
	char buf[32];
	snprintf(buf, sizeof(buf), "gc%d.%03d\n", mseconds / 1000, mseconds % 1000);
	return processSend(std::string(buf));
}

int ExtEplayer3::sendSeekRelative(int seconds)
{
	std::stringstream sstm;
	sstm << "kc" << seconds << std::endl;
	return processSend(sstm.str());
}

void ExtEplayer3::handleProcessStopped(int retval)
{
	removeGraphicSubDir();
	removeCoverFile();
	if (retval == 1 && !mErrorReported)
	{
		errorMessage e;
		e.code = 1;
		e.message = "exteplayer3 did not accept its options (exit code 1)";
		mErrorReported = true;
		recvErrorMessage(e);
	}
	recvStopped(retval);
}

static int jsonInt(cJSON *obj, const char *name, int fallback = 0)
{
	cJSON *item = obj ? cJSON_GetObjectItem(obj, name) : NULL;
	return (item && item->type == cJSON_Number) ? item->valueint : fallback;
}

static double jsonDouble(cJSON *obj, const char *name, double fallback = 0.0)
{
	cJSON *item = obj ? cJSON_GetObjectItem(obj, name) : NULL;
	return (item && item->type == cJSON_Number) ? item->valuedouble : fallback;
}

static std::string jsonStr(cJSON *obj, const char *name)
{
	cJSON *item = obj ? cJSON_GetObjectItem(obj, name) : NULL;
	return (item && item->valuestring) ? std::string(item->valuestring) : std::string();
}

void ExtEplayer3::handleJsonOutput(cJSON *json)
{
	if (!json || !json->child || !json->child->string)
	{
		return;
	}
	const char *key = json->child->string;
	cJSON* value = cJSON_GetObjectItem(json, key);
	if (!value)
	{
		return;
	}

	if (!strcmp(key, "PLAYBACK_PLAY"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			recvStarted(0);
		}
	}
	else if (!strcmp(key, "v_c"))
	{
		videoStream v;
		v.id = jsonInt(value, "id");
		v.description = jsonStr(value, "e");
		v.language_code = jsonStr(value, "n");
		v.width = jsonInt(value, "w");
		v.height = jsonInt(value, "h");
		v.framerate = jsonInt(value, "f");
		cJSON *progressive = cJSON_GetObjectItem(value, "p");
		if (progressive != NULL && progressive->type == cJSON_Number)
		{
			v.progressive = progressive->valueint;
		}
		recvVideoTrackCurrent(0, v);
	}
	else if (!strcmp(key, "a_s"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			int s = jsonInt(value, "id");
			recvAudioTrackSelected(0, s);
			return;
		}
		recvAudioTrackSelected(1, 0);
	}
	else if (!strcmp(key, "a_c"))
	{
		audioStream a;
		a.id = jsonInt(value, "id");
		a.description = jsonStr(value, "e");
		a.language_code = jsonStr(value, "n");
		a.channels = jsonInt(value, "c");
		a.source_codec = jsonStr(value, "o");
		recvAudioTrackCurrent(0, a);
	}
	else if (!strcmp(key, "a_l"))
	{
		std::vector<audioStream> streams;
		for (int i=0; i<cJSON_GetArraySize(value); i++)
		{
			cJSON *subitem = cJSON_GetArrayItem(value, i);
			if (!subitem)
				continue;
			audioStream a;
			a.id = jsonInt(subitem, "id");
			a.description = jsonStr(subitem, "e");
			a.language_code = jsonStr(subitem, "n");
			a.channels = jsonInt(subitem, "c");
			a.source_codec = jsonStr(subitem, "o");
			streams.push_back(a);
		}
		recvAudioTracksList(0, streams);
	}
	else if (!strcmp(key, "a_added"))
	{
		/* Spaet einsetzender HLS-Ton (skyjet18 2736be2): exteplayer3 meldet
		 * selbststaendig, dass gerade zum ersten Mal eine Tonspur
		 * aufgetaucht ist (Cache dort bereits invalidiert) - Liste und
		 * aktuelle Spur aktiv nachziehen, sonst bleibt serviceapp bei der
		 * anfangs leeren Liste von PLAYBACK_PLAY haengen. */
		sendUpdateAudioTracksList();
		sendUpdateAudioTrackCurrent();
	}
	else if (!strcmp(key, "s_s"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			int s = jsonInt(value, "id", -1);
			recvSubtitleTrackSelected(0, s);
			return;
		}
		recvSubtitleTrackSelected(1, -1);
	}
	else if (!strcmp(key, "s_c"))
	{
		subtitleStream s;
		s.id = jsonInt(value, "id");
		s.description = jsonStr(value, "e");
		s.language_code = jsonStr(value, "n");
		recvSubtitleTrackCurrent(0, s);
	}
	else if (!strcmp(key, "s_l"))
	{
		std::vector<subtitleStream> streams;
		for (int i=0; i<cJSON_GetArraySize(value); i++)
		{
			cJSON *subitem = cJSON_GetArrayItem(value, i);
			if (!subitem)
				continue;
			subtitleStream s;
			s.id = jsonInt(subitem, "id");
			s.description = jsonStr(subitem, "e");
			s.language_code = jsonStr(subitem, "n");
			s.is_forced = (jsonInt(subitem, "f") != 0);
			if (!s.is_forced && s.language_code.find("Forced") != std::string::npos)
			{
				s.is_forced = true;
			}
			streams.push_back(s);
		}
		recvSubtitleTracksList(0, streams);
	}
	else if (!strcmp(key, "s_a"))
	{
		subtitleMessage s;
		cJSON *start = cJSON_GetObjectItem(value, "s");
		cJSON *end = cJSON_GetObjectItem(value, "e");
		cJSON *text = cJSON_GetObjectItem(value, "t");
		cJSON *rects = cJSON_GetObjectItem(value, "r");
		s.start_ms = (start && start->type == cJSON_Number) ? (uint32_t)start->valueint : 0;
		s.end_ms = (end && end->type == cJSON_Number) ? (uint32_t)end->valueint : 0;
		if (text && text->valuestring)
			s.text = text->valuestring;
		if (rects && rects->type == cJSON_Array)
		{
			s.graphic = true;
			if (!end || end->type != cJSON_Number)
				s.end_ms = s.start_ms + 30000;
			for (int i = 0; i < cJSON_GetArraySize(rects); i++)
			{
				cJSON *r = cJSON_GetArrayItem(rects, i);
				if (!r)
					continue;
				std::string f = jsonStr(r, "f");
				if (f.empty() || f.find('/') != std::string::npos || f[0] == '.' || mGraphicSubDir.empty())
					continue;
				subtitleImage img;
				img.x = jsonInt(r, "x");
				img.y = jsonInt(r, "y");
				img.w = jsonInt(r, "w");
				img.h = jsonInt(r, "h");
				img.file = mGraphicSubDir + "/" + f;
				s.images.push_back(img);
			}
			if (s.end_ms < s.start_ms)
				s.end_ms = s.start_ms;
		}
		s.duration_ms = (s.end_ms >= s.start_ms) ? (s.end_ms - s.start_ms) : 0;
		recvSubtitleMessage(s);
	}
	else if (!strcmp(key, "s_f"))
	{
		recvSubtitleFlush();
	}
	else if (!strcmp(key, "s_o"))
	{
		/* Antwort auf so1/so0/so */
	}
	else if (!strcmp(key, "a_m"))
	{
		recvAudioChannel(jsonInt(value, "sts"), jsonInt(value, "m", 1));
	}
	else if (!strcmp(key, "EPLAYER3_EXTENDED"))
	{
		mCanForcedOnly = (jsonInt(value, "forcedonly") != 0);
		mCanSelectChannel = (jsonInt(value, "achannel") != 0);
		mCanWind = (jsonInt(value, "trick") != 0);
		mSeekMs = (jsonInt(value, "seekms") != 0);
	}
	else if (!strcmp(key, "PLAYBACK_TRICK_END"))
	{
		recvWindEnd(jsonInt(value, "dir", 1));
	}
	else if (!strcmp(key, "PLAYBACK_TRICK_FAILED"))
	{
		SALOG("ExtEplayer3: trick play failed (dir=%d), waiting for EPLAYER3_EXTENDED trick=0", jsonInt(value, "dir", 1));
		eWarning("ExtEplayer3::handleJsonOutput - trick play failed (dir=%d)", jsonInt(value, "dir", 1));
	}
	else if (!strcmp(key, "m_t"))
	{
		recvMetadata(jsonStr(value, "rt"), jsonStr(value, "t"), jsonStr(value, "a"));
	}
	else if (!strcmp(key, "cover"))
	{
		std::string file = jsonStr(value, "file");
		if (!file.empty())
		{
			mCoverWritten = true;
			recvCover(file);
		}
		else
		{
			mCoverWritten = false;
		}
	}
	else if (!strcmp(key, "c_l"))
	{
		/* Kapitel: {"c_l":[{"id":0,"s":0,"e":4321,"t":"Intro"}, ...]} (ms) */
		std::vector<chapterEntry> chapters;
		if (value && value->type == cJSON_Array)
		{
			for (int i = 0; i < cJSON_GetArraySize(value); i++)
			{
				cJSON *item = cJSON_GetArrayItem(value, i);
				if (!item)
					continue;
				chapterEntry c;
				c.start_ms = (int64_t)jsonDouble(item, "s");
				c.end_ms = (int64_t)jsonDouble(item, "e");
				c.title = jsonStr(item, "t");
				chapters.push_back(c);
			}
		}
		recvChapters(chapters);
	}
	else if (!strcmp(key, "FF_ERROR"))
	{
		errorMessage e;
		e.code = jsonInt(value, "code", -1);
		e.message = jsonStr(value, "msg");
		eWarning("ExtEPlayer3::handleJsonOutput - player error %d: %s", e.code, e.message.c_str());
		mErrorReported = true;
		recvErrorMessage(e);
	}
	else if (!strcmp(key, "PLAYBACK_LENGTH"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			double l = jsonDouble(value, "length");
			recvLength(0, (int)(l * 1000.0));
		}
	}
	else if (!strcmp(key, "J"))
	{
		cJSON *ms = cJSON_GetObjectItem(value, "ms");
		if (ms && ms->type == cJSON_Number)
			recvPosition(0, ms->valueint);
	}
	else if (!strcmp(key, "PLAYBACK_STOP"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			//recvStopped(0);
			return;
		}
		//recvStopped(1);
	}
	else if (!strcmp(key, "PLAYBACK_CONTINUE"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			recvResumed(0);
			return;
		}
		recvResumed(1);
	}
	else if (!strcmp(key, "PLAYBACK_PAUSE"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			recvPaused(0);
			return;
		}
		recvPaused(1);
	}
	else if (!strcmp(key, "PLAYBACK_FASTFORWARD") || !strcmp(key, "PLAYBACK_FASTBACKWARD"))
	{
		int sts = jsonInt(value, "sts");
		if (sts)
		{
			SALOG("ExtEplayer3: %s failed (speed=%d, sts=%d)", key, jsonInt(value, "speed"), sts);
		}
	}
	else if (!strcmp(key, "PLAYBACK_SEEK_ABS"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			recvSeekTo(0, 0);
			return;
		}
		recvSeekTo(1, 0);
	}
	else if (!strcmp(key, "PLAYBACK_SEEK"))
	{
		if (!jsonInt(value, "sts", 1))
		{
			recvSeekRelative(0, 0);
			return;
		}
		recvSeekRelative(1, 0);
	}
	else
	{
		eDebug("ExtEPlayer3::handleJsonOutput - unhandled key \"%s\"", key);
	}
}
