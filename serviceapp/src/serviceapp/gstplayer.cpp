#include <sstream>

#include <lib/base/eerror.h>
#include "gstplayer.h"


std::vector<std::string> GstPlayer::buildCommand()
{
	std::vector<std::string> args;
	args.push_back("gstplayer_gst-1.0");
	args.push_back(mPath);
	for (std::map<std::string,std::string>::const_iterator i(mHeaders.begin()); i!=mHeaders.end(); i++)
	{
		args.push_back("-H");
		args.push_back(i->first + "=" + i->second);
	}
	if (!mPlayerOptions.videoSink.empty())
	{
		args.push_back("-v");
		args.push_back(mPlayerOptions.videoSink);
	}
	if (!mPlayerOptions.audioSink.empty())
	{
		args.push_back("-a");
		args.push_back(mPlayerOptions.audioSink);
	}
	if (mPlayerOptions.subtitleEnabled)
	{
		args.push_back("-e");
	}
	if (mPlayerOptions.bufferDuration >= 0)
	{
		std::stringstream sstm;
		sstm << mPlayerOptions.bufferDuration; 
		args.push_back("-d");
		args.push_back(sstm.str());
	}
	if (mPlayerOptions.bufferSize >= 0)
	{
		std::stringstream sstm;
		sstm << mPlayerOptions.bufferSize; 
		args.push_back("-s");
		args.push_back(sstm.str());
	}
	return args;
}
int GstPlayer::start(eMainloop* context)
{
	return processStart(context);
}

int GstPlayer::sendStop(){ return processSend(std::string("q\n"));}
int GstPlayer::sendForceStop(){ processKill(); return 0;}
int GstPlayer::sendPause(){ return processSend(std::string("p\n"));}
int GstPlayer::sendResume(){ return processSend(std::string("c\n"));}
int GstPlayer::sendUpdateLength(){ return processSend(std::string("l\n"));}
int GstPlayer::sendUpdatePosition(){ return processSend(std::string("j\n"));}
int GstPlayer::sendUpdateAudioTracksList(){ return processSend(std::string("al\n"));}
int GstPlayer::sendUpdateAudioTrackCurrent(){ return processSend(std::string("ac\n"));}

int GstPlayer::sendAudioSelectTrack(int trackId)
{
	std::stringstream sstm;
	sstm << "a" << trackId << std::endl;
	return processSend(sstm.str());
}

int GstPlayer::sendUpdateSubtitleTracksList(){ return processSend(std::string("sl\n"));}
int GstPlayer::sendUpdateSubtitleTrackCurrent(){ return processSend(std::string("sc\n"));}

int GstPlayer::sendSubtitleSelectTrack(int trackId)
{
	std::stringstream sstm;
	sstm << "s" << trackId << std::endl;
	return processSend(sstm.str());
}

int GstPlayer::sendSeekTo(int seconds)
{
	std::stringstream sstm;
	sstm << "gc" << seconds << std::endl;
	return processSend(sstm.str());
}

int GstPlayer::sendSeekRelative(int seconds)
{
	std::stringstream sstm;
	sstm << "kc" << seconds << std::endl;
	return processSend(sstm.str());
}

void GstPlayer::handleProcessStopped(int retval)
{
	recvStopped(0);
}

static int gstJsonInt(cJSON *obj, const char *name, int fallback = 0)
{
	cJSON *item = obj ? cJSON_GetObjectItem(obj, name) : NULL;
	return (item && item->type == cJSON_Number) ? item->valueint : fallback;
}

static double gstJsonDouble(cJSON *obj, const char *name, double fallback = 0.0)
{
	cJSON *item = obj ? cJSON_GetObjectItem(obj, name) : NULL;
	return (item && item->type == cJSON_Number) ? item->valuedouble : fallback;
}

static std::string gstJsonStr(cJSON *obj, const char *name)
{
	cJSON *item = obj ? cJSON_GetObjectItem(obj, name) : NULL;
	return (item && item->valuestring) ? std::string(item->valuestring) : std::string();
}

void GstPlayer::handleJsonOutput(cJSON *json)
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
		if (!gstJsonInt(value, "sts", 1))
		{
			recvStarted(0);
		}
	}
	else if (!strcmp(key, "PLAYBACK_INFO"))
	{
	}
	else if (!strcmp(key, "v_c"))
	{
		videoStream v;
		v.id = gstJsonInt(value, "id");
		v.description = gstJsonStr(value, "e");
		v.language_code = gstJsonStr(value, "n");
		v.width = gstJsonInt(value, "w");
		v.height = gstJsonInt(value, "h");
		v.framerate = gstJsonInt(value, "f");
		cJSON *progressive = cJSON_GetObjectItem(value, "p");
		if (progressive != NULL && progressive->type == cJSON_Number)
		{
			v.progressive = progressive->valueint;
		}
		recvVideoTrackCurrent(0, v);
	}
	else if (!strcmp(key, "a_s"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
			int s = gstJsonInt(value, "id");
			recvAudioTrackSelected(0, s);
			return;
		}
		recvAudioTrackSelected(1, -1);
	}
	else if (!strcmp(key, "a_c"))
	{
		audioStream a;
		a.id = gstJsonInt(value, "id");
		a.description = gstJsonStr(value, "e");
		a.language_code = gstJsonStr(value, "n");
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
			a.id = gstJsonInt(subitem, "id");
			a.description = gstJsonStr(subitem, "e");
			a.language_code = gstJsonStr(subitem, "n");
			streams.push_back(a);
		}
		recvAudioTracksList(0, streams);
	}
	else if (!strcmp(key, "s_s"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
			int s = gstJsonInt(value, "id", -1);
			recvSubtitleTrackSelected(0, s);
			return;
		}
		recvSubtitleTrackSelected(1, -1);
	}
	else if (!strcmp(key, "s_c"))
	{
		subtitleStream s;
		s.id = gstJsonInt(value, "id");
		s.description = gstJsonStr(value, "e");
		s.language_code = gstJsonStr(value, "n");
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
			s.id = gstJsonInt(subitem, "id");
			s.description = gstJsonStr(subitem, "e");
			s.language_code = gstJsonStr(subitem, "n");
			streams.push_back(s);
		}
		recvSubtitleTracksList(0, streams);
	}
	else if (!strcmp(key, "PLAYBACK_SUBTITLE"))
	{
		subtitleMessage s;
		s.start_ms = (uint32_t)gstJsonInt(value, "start");
		s.duration_ms = (uint32_t)gstJsonInt(value, "duration");
		s.end_ms = s.start_ms + s.duration_ms;
		s.text = gstJsonStr(value, "text");
		recvSubtitleMessage(s);
	}
	else if (!strcmp(key, "PLAYBACK_LENGTH"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
			double l = gstJsonDouble(value, "length");
			recvLength(0, (int)(l * 1000.0));
		}
	}
	else if (!strcmp(key, "J"))
	{
		cJSON *ms = cJSON_GetObjectItem(value, "ms");
		if (ms && ms->type == cJSON_Number)
			recvPosition(0, ms->valueint);
	}
	else if (!strcmp(key, "GST_ERROR"))
	{
		errorMessage e;
		e.message = gstJsonStr(value, "msg");
		recvErrorMessage(e);
	}
	else if (!strcmp(key, "GST_MISSING_PLUGIN"))
	{
		errorMessage e;
		e.message = "GStreamer plugin ";
		e.message += gstJsonStr(value, "msg");
		e.message += " is not available!";
		recvErrorMessage(e);
	}
	else if (!strcmp(key, "PLAYBACK_STOP"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
			//recvStopped(0);
			return;
		}
		//recvStopped(1);
	}
	else if (!strcmp(key, "PLAYBACK_CONTINUE"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
			recvResumed(0);
			return;
		}
		recvResumed(1);
	}
	else if (!strcmp(key, "PLAYBACK_PAUSE"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
			recvPaused(0);
			return;
		}
		recvPaused(1);
	}
	else if (!strcmp(key, "PLAYBACK_FASTFORWARD"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
		}
	}
	else if (!strcmp(key, "PLAYBACK_SEEK_ABS"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
			//FIXME
			recvSeekTo(0, 0);
			return;
		}
		recvSeekTo(1, 0);
	}
	else if (!strcmp(key, "PLAYBACK_SEEK"))
	{
		if (!gstJsonInt(value, "sts", 1))
		{
			recvSeekRelative(0, 0);
			return;
		}
		recvSeekRelative(1, 0);
	}
	else
	{
		eDebug("GstPlayer::handleJsonOutput - unhandled key \"%s\"", key);
	}
}
