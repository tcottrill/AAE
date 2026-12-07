//============================================================================
// frontend_video.cpp - the frontend's preview picture: a looping, silent
// video clip, or a still snapshot. See frontend_video.h.
//
// Snapshots work everywhere. Videos are Windows-only for now: elsewhere the
// video half compiles to "not available" and games show their snapshot.
//============================================================================

#include "frontend_video.h"

#include <atomic>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "sys_log.h"
#include "path_helper.h"    // getpathM: the default folders beside the executable
#include "png_loader.h"     // PNG snapshots
#include "jpeg_loader.h"    // JPG snapshots

// Videos need FFmpeg. On Windows it is always built in (vendored headers and
// import libraries, DLLs loaded on demand). Elsewhere it is built in when
// CMake found the system's FFmpeg development packages (AAE_HAVE_FFMPEG);
// without them this file compiles to "no video".
#if defined(_WIN32) || defined(AAE_HAVE_FFMPEG)
#define AAE_FRONTEND_VIDEO 1
#else
#define AAE_FRONTEND_VIDEO 0
#endif

#if AAE_FRONTEND_VIDEO

#include <chrono>
#include <thread>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#endif // AAE_FRONTEND_VIDEO

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// FFmpeg is linked as DELAY-LOADED DLLs: nothing is loaded until the first
// FFmpeg call, and available() checks the files are there before any call is
// made. A machine without the DLLs runs the emulator normally, without video.
// The delay-load itself is a linker option, set in aae.vcxproj
// (DelayLoadDLLs); it cannot be requested from here. The import libraries
// are vendored in system/3rdparty/ffmpeg/lib (paths are relative to the
// Visual Studio project directory, where that build's linker runs). A CMake
// build names the libraries itself and defines AAE_CMAKE_LINKS_FFMPEG.
#ifndef AAE_CMAKE_LINKS_FFMPEG
#pragma comment(lib, "system/3rdparty/ffmpeg/lib/avformat.lib")
#pragma comment(lib, "system/3rdparty/ffmpeg/lib/avcodec.lib")
#pragma comment(lib, "system/3rdparty/ffmpeg/lib/avutil.lib")
#pragma comment(lib, "system/3rdparty/ffmpeg/lib/swscale.lib")
#pragma comment(lib, "delayimp.lib")
#endif

#endif // _WIN32

namespace {

	// The preview is shown in a small box, so anything wider than this is
	// scaled down -- less to copy and upload every frame.
	constexpr int kMaxWidth = 480;

	// Spare pixels after a decoded picture, for swscale's writes past the end
	// of the last row (see the worker). 64 pixels = 256 bytes.
	constexpr size_t kSwsPad = 64;

	// ---- The picture on show (shared by videos and snapshots) ----
	std::mutex            s_frameMutex;
	std::vector<uint32_t> s_front;          // newest complete picture
	int                   s_frontW = 0, s_frontH = 0;
	bool                  s_haveFrame = false;
	std::string           s_showing;        // file on show ("" = none)

	// "<name>|<parent>" -> chosen file, with a leading 'V' or 'I' for its kind
	// ("" when there is nothing).
	std::unordered_map<std::string, std::string> s_mediaCache;

	// <root>/<name><ext>, <root>/<L>/<name><ext>, <root>/<L>/<L>/<name><ext>
	std::string find_file(const char* root, const char* name, const char* ext)
	{
		if (!root || !root[0] || !name || !name[0]) return std::string();

		namespace fs = std::filesystem;
		const unsigned char c0 = (unsigned char)name[0];
		const std::string letter(1, std::isalpha(c0) ? (char)std::toupper(c0) : '#');
		const std::string file = std::string(name) + ext;
		const fs::path base(root);

		const fs::path tries[3] = { base / file, base / letter / file, base / letter / letter / file };
		for (const fs::path& p : tries)
		{
			std::error_code ec;
			if (fs::is_regular_file(p, ec)) return p.string();
		}
		return std::string();
	}

	// Where a kind of preview file lives: the folder set in aae.ini, or, when
	// that is empty, a folder beside the executable -- frontend/videos and
	// frontend/snaps -- which is where files shipped with the emulator go.
	std::string media_root(const char* configured, const char* defaultSub)
	{
		if (configured && configured[0]) return configured;
		return getpathM("frontend", defaultSub);
	}

	// The folder set in aae.ini is tried first and the default folder beside
	// the executable second, the way ROMs and artwork are found. Without the
	// second step a video_path left pointing at a folder the clips were moved
	// out of hid every clip that sits in frontend/videos.
	std::string find_video(const char* name)
	{
		std::string p;
		if (config.video_path && config.video_path[0])
			p = find_file(config.video_path, name, ".mp4");
		if (p.empty())
			p = find_file(media_root(nullptr, "videos").c_str(), name, ".mp4");
		return p;
	}

	std::string find_snapshot(const char* name)
	{
		std::string p;
		if (config.snap_path && config.snap_path[0])
		{
			p = find_file(config.snap_path, name, ".png");
			if (p.empty()) p = find_file(config.snap_path, name, ".jpg");
		}
		if (p.empty())
		{
			const std::string root = media_root(nullptr, "snaps");
			p = find_file(root.c_str(), name, ".png");
			if (p.empty()) p = find_file(root.c_str(), name, ".jpg");
		}
		return p;
	}

	// True when the file starts with the 8-byte PNG signature.
	bool file_is_png(const std::string& path)
	{
		static const unsigned char kSig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
		unsigned char head[8] = {};
		std::ifstream in(std::filesystem::path(path), std::ios::binary);
		if (!in.read(reinterpret_cast<char*>(head), sizeof head)) return false;
		return std::memcmp(head, kSig, sizeof head) == 0;
	}

	void clear_picture()
	{
		std::lock_guard<std::mutex> lk(s_frameMutex);
		s_haveFrame = false;
	}

#if AAE_FRONTEND_VIDEO

	std::thread        s_thread;
	std::atomic<bool>  s_stop{ false };

	// Sleep until `when`, waking early if asked to stop. False = stop.
	bool wait_until(std::chrono::steady_clock::time_point when)
	{
		using namespace std::chrono;
		while (!s_stop.load())
		{
			const auto now = steady_clock::now();
			if (now >= when) return true;
			const auto left = duration_cast<milliseconds>(when - now);
			std::this_thread::sleep_for(left > milliseconds(8) ? milliseconds(8) : left);
		}
		return false;
	}

	void worker(std::string path)
	{
		AVFormatContext* fmt = nullptr;
		AVCodecContext*  dec = nullptr;
		SwsContext*      sws = nullptr;
		AVPacket*        pkt = nullptr;
		AVFrame*         frm = nullptr;
		std::vector<uint32_t> back;

		do
		{
			if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) != 0) {
				LOG_INFO("Preview: cannot open %s", path.c_str());
				break;
			}
			if (avformat_find_stream_info(fmt, nullptr) < 0) break;

			const int vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
			if (vIdx < 0) break;

			const AVCodecParameters* par = fmt->streams[vIdx]->codecpar;
			const AVCodec* codec = avcodec_find_decoder(par->codec_id);
			if (!codec) break;
			dec = avcodec_alloc_context3(codec);
			if (!dec) break;
			avcodec_parameters_to_context(dec, par);
			dec->thread_count = 2;      // small clips; leave the cores to the emulator
			if (avcodec_open2(dec, codec, nullptr) < 0) break;

			const int srcW = dec->width, srcH = dec->height;
			if (srcW <= 0 || srcH <= 0) break;

			// Output size: native, or scaled down to kMaxWidth keeping shape.
			int outW = srcW, outH = srcH;
			if (outW > kMaxWidth) {
				outH = (int)((int64_t)srcH * kMaxWidth / srcW);
				outW = kMaxWidth;
			}
			outW &= ~1; outH &= ~1;
			if (outW < 2 || outH < 2) break;

			pkt = av_packet_alloc();
			frm = av_frame_alloc();
			if (!pkt || !frm) break;
			// swscale's SIMD row writers may store past the end of a row. Inside
			// the picture that lands on the next row, which is then written
			// properly; after the LAST row it lands past the buffer. Measured:
			// 32 bytes for a 360-wide clip (superpac.mp4), which corrupted the
			// heap and crashed the frontend a moment later. So the buffer
			// carries kSwsPad spare pixels after the picture.
			const size_t picPixels = (size_t)outW * outH + kSwsPad;
			back.resize(picPixels);

			const AVRational tb = fmt->streams[vIdx]->time_base;
			AVPixelFormat swsFmt = AV_PIX_FMT_NONE;
			auto clockStart = std::chrono::steady_clock::now();
			double firstPts = -1.0;
			bool failed = false;

			while (!s_stop.load() && !failed)
			{
				const int rd = av_read_frame(fmt, pkt);
				if (rd < 0)
				{
					// End of the clip: go round again.
					av_seek_frame(fmt, vIdx, 0, AVSEEK_FLAG_BACKWARD);
					avcodec_flush_buffers(dec);
					clockStart = std::chrono::steady_clock::now();
					firstPts = -1.0;
					// A file that cannot be read at all must not spin the CPU.
					if (!wait_until(clockStart + std::chrono::milliseconds(30))) break;
					continue;
				}

				if (pkt->stream_index == vIdx && avcodec_send_packet(dec, pkt) == 0)
				{
					while (!s_stop.load() && avcodec_receive_frame(dec, frm) == 0)
					{
						// (Re)build the converter if the decoder's format changes.
						// A frame of another size than the stream announced would be
						// converted with the wrong source size: skip it.
						if (frm->width != srcW || frm->height != srcH) continue;

						if (!sws || swsFmt != (AVPixelFormat)frm->format)
						{
							if (sws) sws_freeContext(sws);
							swsFmt = (AVPixelFormat)frm->format;
							sws = sws_getContext(frm->width, frm->height, swsFmt,
								outW, outH, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
							if (!sws) { failed = true; break; }
						}

						// Hold the frame until its time comes.
						const int64_t ts = (frm->best_effort_timestamp != AV_NOPTS_VALUE)
							? frm->best_effort_timestamp : frm->pts;
						double pts = (ts != AV_NOPTS_VALUE) ? ts * av_q2d(tb) : 0.0;
						if (firstPts < 0.0) firstPts = pts;
						pts -= firstPts;
						if (pts < 0.0) pts = 0.0;
						if (!wait_until(clockStart +
							std::chrono::microseconds((int64_t)(pts * 1000000.0))))
							break;

						uint8_t* dst[4] = { (uint8_t*)back.data(), nullptr, nullptr, nullptr };
						int      lin[4] = { outW * 4, 0, 0, 0 };
						sws_scale(sws, frm->data, frm->linesize, 0, frm->height, dst, lin);

						{
							std::lock_guard<std::mutex> lk(s_frameMutex);
							s_front.swap(back);
							s_frontW = outW;
							s_frontH = outH;
							s_haveFrame = true;
						}
						if (back.size() != picPixels)
							back.resize(picPixels);
					}
				}
				av_packet_unref(pkt);
			}
		} while (false);

		if (sws) sws_freeContext(sws);
		if (frm) av_frame_free(&frm);
		if (pkt) av_packet_free(&pkt);
		if (dec) avcodec_free_context(&dec);
		if (fmt) avformat_close_input(&fmt);
	}

	void stop_worker()
	{
		if (s_thread.joinable())
		{
			s_stop.store(true);
			s_thread.join();
		}
		s_stop.store(false);
	}

#else   // no video in this build

	void stop_worker() {}

#endif

}  // namespace

namespace fevid {

#ifdef _WIN32
	bool available()
	{
		static int state = -1;      // -1 not checked, 0 missing, 1 present
		if (state < 0)
		{
			// Every DLL the decoder needs, including the one avcodec pulls in
			// itself. Loading them here also means the delay-load stubs find
			// them already in the process.
			static const char* const kDlls[] = {
				"avutil-59.dll", "swresample-5.dll", "swscale-8.dll",
				"avcodec-61.dll", "avformat-61.dll" };
			state = 1;
			for (const char* d : kDlls)
			{
				if (!LoadLibraryA(d))
				{
					LOG_INFO("Preview videos off: %s not found beside the executable", d);
					state = 0;
					break;
				}
			}
			if (state == 1) LOG_INFO("Preview videos: FFmpeg loaded");
		}
		return state == 1;
	}
#elif AAE_FRONTEND_VIDEO
	// Linked against the system's FFmpeg in the ordinary way: if the program
	// started, the libraries are there.
	bool available() { return true; }
#else
	bool available() { return false; }
#endif

	std::string find_media(const char* driverName, const char* parentName, bool* isVideo)
	{
		if (isVideo) *isVideo = false;
		if (!driverName || !driverName[0]) return std::string();
		const bool hasParent = parentName && parentName[0];

		const std::string key = std::string(driverName) + "|" + (hasParent ? parentName : "");
		auto it = s_mediaCache.find(key);
		if (it == s_mediaCache.end())
		{
			// The game's own files first -- clip, then snapshot -- and only then
			// its parent's. A clone's own picture beats the parent's clip: a
			// clone can be a different game entirely (vbrakout on Tempest
			// hardware), and a snapshot made for it was made to be seen.
			std::string found;
			char kind = 'I';
			const char* names[2] = { driverName, hasParent ? parentName : nullptr };
			for (const char* n : names)
			{
				if (!n) break;
				if (available())
				{
					found = find_video(n);
					if (!found.empty()) { kind = 'V'; break; }
				}
				found = find_snapshot(n);
				if (!found.empty()) { kind = 'I'; break; }
			}
			it = s_mediaCache.emplace(key, found.empty() ? std::string() : (kind + found)).first;
		}

		if (it->second.empty()) return std::string();
		if (isVideo) *isVideo = (it->second[0] == 'V');
		return it->second.substr(1);
	}

	void show_for(const char* driverName, const char* parentName)
	{
		bool isVideo = false;
		const std::string path = find_media(driverName, parentName, &isVideo);
		if (path.empty())  play("");
		else if (isVideo)  play(path.c_str());
		else               show_image(path.c_str());
	}

	void play(const char* path)
	{
		const std::string want = path ? path : "";
		if (want == s_showing) return;

		stop_worker();
		clear_picture();
		s_showing.clear();
		if (want.empty() || !available()) return;

#if AAE_FRONTEND_VIDEO
		s_showing = want;
		s_thread = std::thread(worker, want);
#endif
	}

	void show_image(const char* path)
	{
		const std::string want = path ? path : "";
		if (want == s_showing) return;

		stop_worker();
		clear_picture();
		s_showing.clear();
		if (want.empty()) return;

		// Remember the request even if the file turns out to be unreadable, so
		// a bad file is tried once and not on every frame.
		s_showing = want;

		// A snapshot is a .png or a .jpg. Choose the decoder by the file's own
		// bytes, not its name: PNG goes to png_loader, anything else to jpeg_loader.
		// Each decoder's result must be freed by its own free function.
		const bool isPng = file_is_png(want);
		int w = 0, h = 0, comp = 0;
		unsigned char* img = isPng
			? png_loader::load(want.c_str(), &w, &h, &comp, 4)
			: jpeg_loader::load(want.c_str(), &w, &h, &comp, 4);
		if (!img || w <= 0 || h <= 0)
		{
			const char* why = img ? nullptr : (isPng ? png_loader::failure_reason() : jpeg_loader::failure_reason());
			LOG_INFO("Preview: cannot read %s%s%s", want.c_str(), why ? ": " : "", why ? why : "");
			if (img)
			{
				if (isPng) png_loader::image_free(img);
				else       jpeg_loader::image_free(img);
			}
			return;
		}

		// Shrink a large picture by a whole-number step: it is going into a
		// small box, and a smaller picture is cheaper to hand to the renderer
		// every frame.
		int step = 1;
		while (w / step > kMaxWidth) ++step;
		const int outW = w / step, outH = h / step;

		std::vector<uint32_t> pic((size_t)outW * outH);
		const uint32_t* src = (const uint32_t*)img;
		for (int y = 0; y < outH; ++y)
			for (int x = 0; x < outW; ++x)
				pic[(size_t)y * outW + x] = src[(size_t)(y * step) * w + (x * step)] | 0xFF000000u;
		if (isPng) png_loader::image_free(img);
		else       jpeg_loader::image_free(img);

		std::lock_guard<std::mutex> lk(s_frameMutex);
		s_front.swap(pic);
		s_frontW = outW;
		s_frontH = outH;
		s_haveFrame = true;
	}

	bool lock_frame(const uint32_t** pixels, int* width, int* height)
	{
		s_frameMutex.lock();
		if (!s_haveFrame || s_front.empty())
		{
			s_frameMutex.unlock();
			return false;
		}
		*pixels = s_front.data();
		*width = s_frontW;
		*height = s_frontH;
		return true;
	}

	void unlock_frame() { s_frameMutex.unlock(); }

	void shutdown()
	{
		stop_worker();
		clear_picture();
		s_showing.clear();
	}

}  // namespace fevid
