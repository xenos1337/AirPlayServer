#pragma once
#include <Windows.h>
#include <string>
#include "Airplay2Head.h"
#include "AirPlayCore.h"

struct IMFDXGIDeviceManager;
struct IMFMediaEngine;
class CVideoStreamNotify;

// Plays videos a sender hands over as a URL, with Windows' media engine. It
// loads the video itself, so the sender's screen can be off meanwhile.
//
// The engine only lives on a private thread. Every other method records what
// is wanted under m_lock and wakes that thread, so none of them blocks; they
// can be called from any thread.
class CVideoStream
{
public:
	CVideoStream();
	~CVideoStream();

	// Both on the UI thread, which owns the view.
	bool start(HWND topLevel, const ApCallbacks& callbacks);
	void shutdown();
	HWND viewWindow() const { return m_view; }

	// False if this PC cannot play videos.
	bool play(const char* url, double startSeconds);
	// The sender ended the video.
	void stop();
	// The user ended the video; the sender is told that it is over.
	void close();
	void setRate(double rate);
	void seek(double seconds);
	void setSenderVolume(double volume);  // 0.0 to 1.0
	void setLocalVolume(int percent);
	void getPlayback(SFgVideoPlayback* playback);
	// A video is loading, playing or paused.
	bool isActive();

private:
	static DWORD WINAPI threadProc(LPVOID parameter);
	static LRESULT CALLBACK viewProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

	// Playback thread
	void run();
	bool openEngine(const std::string& url);
	void closeEngine();
	void updateEngine();
	void updateVideoRect();
	void end(int state);

	ApCallbacks m_callbacks = {};
	HWND m_view = NULL;
	bool m_cursorHidden = false;        // UI thread
	LPARAM m_cursorPosition = -1;       // UI thread
	HANDLE m_thread = NULL;
	HANDLE m_wake = NULL;

	SRWLOCK m_lock;                     // Guards the members up to the next blank line
	bool m_quit = false;
	LONG m_request = 0;                 // Counts play(), stop() and close()
	std::string m_url;                  // What m_request asked for; empty to end the video
	SFgVideoPlayback m_playback = {};
	bool m_seekPending = false;         // m_playback.position is where to go
	double m_rate = 1.0;
	double m_senderVolume = 1.0;
	double m_localVolume = 1.0;

	// Playback thread only
	LONG m_appliedRequest = 0;
	bool m_playing = false;             // Between videoStreamChanged(1) and (0)
	double m_appliedRate = -1.0;
	RECT m_videoRect = {};
	SIZE m_viewSize = {};
	IMFMediaEngine* m_engine = NULL;
	CVideoStreamNotify* m_notify = NULL;
	IMFDXGIDeviceManager* m_deviceManager = NULL;
};
