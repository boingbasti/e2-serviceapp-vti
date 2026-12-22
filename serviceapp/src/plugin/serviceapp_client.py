import os

from enigma import eEnv

import serviceapp


ID_SERVICEMP3 = 4097
ID_SERVICEGSTPLAYER = 5001
ID_SERVICEEXTEPLAYER3 = 5002

OPTIONS_SERVICEMP3_GSTPLAYER = 0
OPTIONS_SERVICEMP3_EXTEPLAYER3 = 0
OPTIONS_SERVICEMP3 = 0
OPTIONS_SERVICEGSTPLAYER = 1
OPTIONS_SERVICEEXTEPLAYER3 = 2
OPTIONS_USER = 3

_SERVICEMP3_REPLACE_PATH = eEnv.resolve("$sysconfdir/enigma2/serviceapp_replaceservicemp3")


def isExtEplayer3Available():
	return os.path.isfile(eEnv.resolve("$bindir/exteplayer3"))


def isGstPlayerAvailable():
	return os.path.isfile(eEnv.resolve("$bindir/gstplayer_gst-1.0"))


def isServiceMP3Replaced():
	return os.path.isfile(_SERVICEMP3_REPLACE_PATH)


def setServiceMP3Replace(replace):
	if replace:
		open(_SERVICEMP3_REPLACE_PATH, "wb").close()
	else:
		if os.path.isfile(_SERVICEMP3_REPLACE_PATH):
			os.remove(_SERVICEMP3_REPLACE_PATH)


def setServiceMP3GstPlayer():
	serviceapp.servicemp3_gstplayer_enable()


def setServiceMP3ExtEplayer3():
	serviceapp.servicemp3_exteplayer3_enable()


def setUseUserSettings():
	serviceapp.use_user_settings()


def setServiceAppSettings(settingId, HLSExplorer, autoSelectStream, connectionSpeedInKb, autoTurnOnSubtitles=2, HLSAudioFilter=True, debugLoggingEnabled=None, probeMovieLengthEnabled=None, servicenameWorkaroundEnabled=None):
	# debugLoggingEnabled=None statt False: faellt ein Aufrufer (z.B. ein fremdes
	# Plugin) diesen Parameter weg, soll der C-seitige Sentinel greifen und das
	# bestehende Logging-Setting NICHT ungewollt abgeschaltet werden.
	#
	# autoTurnOnSubtitles ist seit dem Forced-Untertitel-Feature kein reines
	# bool mehr, sondern 0=Off/1=Forced only/2=All (SUBTITLE_AUTO_* in
	# serviceapp.h). Default bewusst 2 statt 0, um das alte Verhalten von
	# "autoTurnOnSubtitles=True" fuer Aufrufer ohne diesen Parameter nicht zu
	# aendern. int(...) macht alte True/False-Aufrufe explizit zu 1/0.
	autoTurnOnSubtitles = int(autoTurnOnSubtitles)
	# probeMovieLengthEnabled/servicenameWorkaroundEnabled koennen in der C-Varargs-
	# Reihenfolge nur mitgegeben werden, wenn alle vorherigen optionalen Parameter
	# auch mitgegeben werden - fehlen sie, werden sie aus dem aktuellen Setting
	# nachgezogen, damit sie nicht ungewollt auf ihren C-seitigen Default
	# zurueckfallen (gleiches Muster wie pcmAudioExportEnabled in
	# setExtEplayer3Settings).
	def _current(name, fallback):
		from Components.config import config
		try:
			return getattr(config.plugins.serviceapp, name).value
		except Exception:
			return fallback

	extra = []
	if debugLoggingEnabled is not None:
		extra.append(debugLoggingEnabled)
		if probeMovieLengthEnabled is not None:
			extra.append(probeMovieLengthEnabled)
			if servicenameWorkaroundEnabled is not None:
				extra.append(servicenameWorkaroundEnabled)
		elif servicenameWorkaroundEnabled is not None:
			extra.append(_current("probe_movie_length", True))
			extra.append(servicenameWorkaroundEnabled)
	elif probeMovieLengthEnabled is not None:
		extra.append(_current("debug_logging", False))
		extra.append(probeMovieLengthEnabled)
		if servicenameWorkaroundEnabled is not None:
			extra.append(servicenameWorkaroundEnabled)
	elif servicenameWorkaroundEnabled is not None:
		extra.append(_current("debug_logging", False))
		extra.append(_current("probe_movie_length", True))
		extra.append(servicenameWorkaroundEnabled)
	return serviceapp.serviceapp_set_setting(settingId, HLSExplorer, autoSelectStream, connectionSpeedInKb, autoTurnOnSubtitles, HLSAudioFilter, *extra)

def setGstreamerPlayerSettings(settingId, videoSink, audioSink, subtitleEnabled, bufferSize, bufferDuration):
	return serviceapp.gstplayer_set_setting(settingId, videoSink, audioSink, subtitleEnabled, bufferSize, bufferDuration)

def setExtEplayer3Settings(settingId, aacSwDecoding, dtsSwDecoding, wmaSwDecoding, lpcmInjection, downmix, hlsQualityMode=0, hlsAudioDefaultOnly=False, debugLoggingEnabled=None, pcmAudioExportEnabled=None, liveSyncEnabled=None, dtsTranscoding=None, truehdTranscoding=None, aacHeTranscoding=None):
	# Gleicher Sentinel-Gedanke wie oben: optionale Parameter koennen in der
	# C-Varargs-Reihenfolge nur bis zum letzten gesetzten Argument uebergeben
	# werden. Fehlt ein davor liegender Parameter, wird er aus dem aktuellen
	# Setting nachgezogen, damit er nicht ungewollt auf False/0 zurueckfaellt.
	opts = [
		debugLoggingEnabled,
		pcmAudioExportEnabled,
		liveSyncEnabled,
		dtsTranscoding,
		truehdTranscoding,
		aacHeTranscoding,
	]
	last = -1
	for idx, val in enumerate(opts):
		if val is not None:
			last = idx
	extra = []
	if last >= 0:
		key = {
			OPTIONS_SERVICEMP3: "servicemp3",
			OPTIONS_SERVICEEXTEPLAYER3: "serviceexteplayer3",
		}.get(settingId)

		def _cur_global(name, fallback):
			try:
				from Components.config import config
				return getattr(config.plugins.serviceapp, name).value
			except Exception:
				return fallback

		def _cur_ext3(name, fallback):
			if not key:
				return fallback
			try:
				from Components.config import config
				return getattr(config.plugins.serviceapp.exteplayer3[key], name).value
			except Exception:
				return fallback

		def _cur_xcode_mode(name):
			val = _cur_ext3(name, "no")
			return {"ac3": 1, "eac3": 2}.get(val, 0)

		fallbacks = [
			lambda: _cur_global("debug_logging", False),
			lambda: _cur_ext3("pcm_audio_export", False),
			lambda: _cur_ext3("live_sync", False),
			lambda: _cur_xcode_mode("dts_transcoding"),
			lambda: _cur_xcode_mode("truehd_transcoding"),
			lambda: _cur_ext3("aac_he_transcoding", "no") == "aaclc",
		]
		for idx in range(last + 1):
			extra.append(opts[idx] if opts[idx] is not None else fallbacks[idx]())

	return serviceapp.exteplayer3_set_setting(settingId, aacSwDecoding, dtsSwDecoding, wmaSwDecoding, lpcmInjection, downmix, hlsQualityMode, hlsAudioDefaultOnly, *extra)

