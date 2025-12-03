#ifndef TELEMETRY_VIEWER2_H
#define TELEMETRY_VIEWER2_H

// Define ANGELIC_TELEMETRY_DISABLE to completely remove runtime telemetry implementation
// while keeping the public API (Telemetry::Viewer) available as inert stubs. This reduces
// build dependencies (no Windows / GDI+ / Media Foundation includes) and avoids linkage.
// Usage:
//   Add `PublicDefinitions.Add("ANGELIC_TELEMETRY_DISABLE");` in your *.Build.cs to disable.

// (Removed erroneous global advanced processing snippet that referenced undefined hr/attrs.)
#ifdef ANGELIC_TELEMETRY_DISABLE

#include <map>
#include <string>
#include <variant>
#include <vector>

namespace Telemetry
{

	using Var = std::variant<int, float, std::string>;

	struct Vec2f
	{
		float x, y;
	};

	struct Vec3f
	{
		float x, y, z;
	};
	struct Transform3D
	{
		Vec3f pos;
		Vec3f rot_deg;
		Vec3f scale;
	};

	using HBITMAP = void*; // Opaque placeholder when disabled

	struct Frame
	{
		HBITMAP								   bmp = nullptr; // always null in disabled build
		int									   width = 0;
		int									   height = 0;
		std::map<std::string, Var>			   tele;
		std::map<std::string, Vec2f> p2d;
		std::map<std::string, Vec3f>		   p3d;
		std::map<std::string, Transform3D>	   t3d;
		int									   delay_ms = 33;
	};

	class Viewer
	{
		// NV12 mode accessor removed (NV12 fallback stripped out).
	public:
		void EnableMp4Recording(const std::wstring&, int = 30) {}
		void Capture(const std::map<std::string, Var>&) { /* no-op */ }
		void Capture(const std::map<std::string, Var>& tele, int /*delay_ms*/,
			const std::map<std::string, Vec2f>& p2 = {}, const std::map<std::string, Vec3f>& p3 = {},
			const std::map<std::string, Transform3D>& t3 = {})
		{
			Frame f;
			f.tele = tele;
			f.p2d = p2;
			f.p3d = p3;
			f.t3d = t3;
			frames.push_back(f);
		}
		void Event(const std::string&, const Vec3f&) {}
		void Show() { /* disabled */ }
		void LoadFrames(const std::vector<Frame>& input) { frames = input; }
		void ClearFrames() { frames.clear(); }
		bool SaveToFile(const std::wstring&, bool = false) { return false; }
		bool LoadFromFile(const std::wstring&) { return false; }

	private:
		std::vector<Frame> frames;
	};

} // namespace Telemetry

#else // ANGELIC_TELEMETRY_DISABLE not defined: full implementation

#define NOMINMAX
#include <ShellScalingApi.h>
#include <gdiplus.h>
#include <windows.h>
#include <windowsx.h>
// NV12 fallback helpers removed; using RGB32 only.
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "Shcore.lib")
// (Diagnostics variables relocated into MfMp4Reader; removed global copies.)
#include <commdlg.h>
#pragma comment(lib, "Comdlg32.lib")

// Avoid Windows macro collisions with Unreal methods (e.g., UTextureRenderTarget2D::UpdateResource)
#if defined(UpdateResource)
#undef UpdateResource
#endif

// Media Foundation (for optional MP4 recording/reading â€” no external deps)
#include <wrl/client.h>

// Media Foundation headers required for MP4 writer/reader functionality
#include <codecapi.h> // For advanced H.264 encoder controls
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
// Removed stray NV12 decode block (was invalid at global scope).
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")
#include <atomic>
#include <cwctype>
#include <mutex>
#include <thread>

#define _USE_MATH_DEFINES
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <iomanip>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <variant>
#include <vector>
// NV12 sequential decode removed.
#include <deque> // ring cache for decoded frames to reduce MF reader reopen (avrt.dll churn)
#include <fstream>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace Telemetry
{
	// NV12 mode flag removed.

// Menu command identifiers (simple File menu for RTT viewer)
#define ID_FILE_SAVE 1001
#define ID_FILE_LOAD 1002
#define ID_FILE_EXIT 1003
#define ID_FILE_EXPORT_RANGE 1004

	using Var = std::variant<int, float, std::string>;

	struct Vec2f
	{
		float x, y;
	};

	struct Vec3f
	{
		float x, y, z;
	};

	struct Transform3D
	{
		Vec3f pos;
		Vec3f rot_deg; // roll (X), pitch (Y), yaw (Z)
		Vec3f scale;
	};

	struct EventData
	{
		std::string name;
		Vec3f		color;
	};

	struct Frame
	{
		HBITMAP								   bmp = nullptr;
		int									   width = 0;
		int									   height = 0;
		std::map<std::string, Var>			   tele;
		std::map<std::string, Vec2f> p2d;
		std::map<std::string, Vec3f>		   p3d;
		std::map<std::string, Transform3D>	   t3d;
		std::vector<EventData>				   events;
		int									   delay_ms = 33;
	};

	// Compression mode used when serializing bitmaps (version >=2)
	enum class BitmapCompression : uint8_t
	{
		RawBGRA = 0,
		PNG = 1,
		JPEG = 2
	};

	class Viewer
	{
	public:
		// Video recording is always enabled; frames stream into a temporary MP4 which is
		// renamed beside the telemetry file upon SaveTelemetry. No explicit enable needed.

		// Adjust average bitrate for MP4 output (default 8 Mbps). Lowering reduces size at quality cost.
		void SetVideoBitrate(UINT32 avgBitrate) { video_bitrate = (avgBitrate >= 100000) ? avgBitrate : 100000; }

		enum class VideoQualityPreset
		{
			UltraQuality,
			HighQuality,
			Balanced,
			HighCompression
		};
		void SetVideoQualityPreset(VideoQualityPreset preset)
		{
			switch (preset)
			{
			case VideoQualityPreset::UltraQuality:	  // 10x previous balanced quality, allow up to 4K capture
				SetVideoBitrate(80'000'000);		  // 80 Mbps
				capture_max_pixels = 3840.0 * 2160.0; // 4K cap
				ultra_sharp_enabled = true;			  // enable advanced encoder tweaks
				break;
			case VideoQualityPreset::HighQuality:	  // Larger file, better visual fidelity
				SetVideoBitrate(12'000'000);		  // 12 Mbps
				capture_max_pixels = 1920.0 * 1080.0; // allow full HD
				ultra_sharp_enabled = false;
				break;
			case VideoQualityPreset::Balanced:
				SetVideoBitrate(8'000'000); // 8 Mbps
				capture_max_pixels = 1280.0 * 720.0;
				ultra_sharp_enabled = false;
				break;
			case VideoQualityPreset::HighCompression: // Smaller file, lower quality
				SetVideoBitrate(4'000'000);			  // 4 Mbps
				capture_max_pixels = 854.0 * 480.0;	  // 480p cap
				ultra_sharp_enabled = false;
				break;
			}
		}
		// Manual override to force ultra sharp mode without changing preset (e.g., after initialization).
		void EnableUltraSharp(bool enable) { ultra_sharp_enabled = enable; }

		// Select compression for bitmap payloads when includeBitmaps=true in SaveToFile.
		void SetBitmapCompression(BitmapCompression mode, int jpegQuality = 85)
		{
			bmp_compression = mode;
			jpeg_quality = std::clamp(jpegQuality, 1, 100);
		}
		// Configure maximum total pixels for captured screenshots (width*height). Lower for smaller files.
		void SetCaptureResolutionCap(double pixelsTotal) { capture_max_pixels = std::max(1000.0, pixelsTotal); }
		// Toggle full preload vs async decode thread. Switching off full preload enables background decoding.
		void SetFullVideoPreloadEnabled(bool enable)
		{
			full_video_preload_enabled = enable;
			if (enable)
			{
				StopAsyncWorker();
			}
			else if (video_mode && async_mode_enabled)
			{
				StartAsyncWorker();
			}
		}
		// Adjust JPEG quality (1-100). Lower quality yields smaller size.
		void SetJpegQuality(int q) { jpeg_quality = std::clamp(q, 1, 100); }

		void Event(const std::string& name, const Vec3f& color) { pending_events.push_back({ name, color }); }

		void Capture(const std::map<std::string, Var>& tele)
		{
			Frame f;
			CaptureScreen(f);
			f.tele = tele;
			f.events = std::move(pending_events);
			if ((int)f.events.size() > max_events_per_frame)
				max_events_per_frame = (int)f.events.size();
			pending_events.clear();
			HandleVideoWriteAndMaybeDiscard(f);
			frames.push_back(f);
		}

		void Capture(const std::map<std::string, Var>& tele, int delay_ms,
			const std::map<std::string, Vec2f>& p2 = {}, const std::map<std::string, Vec3f>& p3 = {},
			const std::map<std::string, Transform3D>& t3 = {})
		{
			Frame f;
			CaptureScreen(f);
			f.tele = tele;
			f.p2d = p2;
			f.p3d = p3;
			f.t3d = t3;
			f.events = std::move(pending_events);
			if ((int)f.events.size() > max_events_per_frame)
				max_events_per_frame = (int)f.events.size();
			pending_events.clear();
			f.delay_ms = delay_ms;
			HandleVideoWriteAndMaybeDiscard(f);
			frames.push_back(f);
		}

		void Show()
		{
			// Allow opening the window even with no frames so user can Load telemetry via the File menu.
			if (video_mode)
				FinalizeVideo();
			EnableDpiAwareness();
			Gdiplus::GdiplusStartupInput gi;
			Gdiplus::GdiplusStartup(&gdipToken, &gi, nullptr);
			if (!frames.empty())
			{
				BuildDatasets();
			}
			RegisterWindowClass();
			int screen_h = GetSystemMetrics(SM_CYSCREEN);
			int win_h = std::min(900, screen_h - 100);
			hwnd = CreateWindowW(L"TelemetryWindow", L"Real Time Telemetry", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
				CW_USEDEFAULT, CW_USEDEFAULT, 1280, win_h, nullptr, nullptr, GetModuleHandleW(nullptr), this);
			// Simple File menu with Save / Load / Exit
			HMENU hMenuBar = CreateMenu();
			HMENU hFile = CreatePopupMenu();
			AppendMenuW(hFile, MF_STRING, ID_FILE_SAVE, L"&Save Telemetry...");
			AppendMenuW(hFile, MF_STRING, ID_FILE_LOAD, L"&Load Telemetry...");
			AppendMenuW(hFile, MF_STRING, ID_FILE_EXPORT_RANGE, L"&Export Selected Range...");
			AppendMenuW(hFile, MF_SEPARATOR, 0, NULL);
			AppendMenuW(hFile, MF_STRING, ID_FILE_EXIT, L"E&xit");
			AppendMenuW(hMenuBar, MF_POPUP, (UINT_PTR)hFile, L"&File");
			SetMenu(hwnd, hMenuBar);
			MSG msg;
			while (GetMessageW(&msg, nullptr, 0, 0))
			{
				TranslateMessage(&msg);
				DispatchMessageW(&msg);
			}
			for (auto& f : frames)
				if (f.bmp)
					DeleteObject(f.bmp);
			if (decoded_cache_bmp)
			{
				DeleteObject(decoded_cache_bmp);
				decoded_cache_bmp = nullptr;
			}
			reader.Close();
			Gdiplus::GdiplusShutdown(gdipToken);
		}

		// New: load externally sourced frames (e.g., from binary file capture)
		// Discards existing frames and replaces with provided list. Bitmaps in existing frames are freed.
		void LoadFrames(const std::vector<Frame>& input)
		{
			for (auto& f : frames)
				if (f.bmp)
					DeleteObject(f.bmp);
			frames = input; // copy
		}

		void ClearFrames()
		{
			for (auto& f : frames)
				if (f.bmp)
					DeleteObject(f.bmp);
			frames.clear();
		}

		// Save only telemetry (and optionally bitmaps) to a compact binary file.
		// includeBitmaps=false will store all numeric/categorical/2D/3D/transform data without image payloads.
		// Returns true on success.
		// New: Save telemetry only (no embedded external video path). Caller handles mp4 separately.
		bool SaveTelemetry(const std::wstring& path, bool includeBitmaps = false)
		{
			// Finalize current recording before writing telemetry so temp video flushes.
			// Preserve whether writer was ever active this session BEFORE FinalizeVideo resets writer_inited.
			bool writer_active_this_session = writer_was_active;
			if (writer_inited)
			{
				FinalizeVideo();
			}
			std::ofstream os(path, std::ios::binary);
			if (!os)
				return false;
			BeginProgress(L"Saving Telemetry", (int)frames.size());
			auto w32 = [&](uint32_t v) { os.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
			auto w64 = [&](uint64_t v) { os.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
			auto wf = [&](float v) { os.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
			auto w8 = [&](uint8_t v) { os.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
			auto wstr = [&](const std::string& s) {
				uint32_t n = (uint32_t)s.size();
				w32(n);
				if (n)
					os.write(s.data(), n);
				};
			// Header (version 3 adds frame_index_offset; normal telemetry offset = 0)
			uint32_t magic = 0x594D4C54; // 'TLMY'
			uint32_t version = 5;		 // Version 5: Events support
			w32(magic);
			w32(version);
			w64((uint64_t)0); // frame_index_offset = 0 for full export
			w64((uint64_t)frames.size());
			// For each frame
			for (size_t i = 0; i < frames.size(); ++i)
			{
				const Frame& f = frames[i];
				// Write basic
				int32_t w = f.width, h = f.height;
				int32_t delay = f.delay_ms;
				os.write(reinterpret_cast<const char*>(&w), sizeof(w));
				os.write(reinterpret_cast<const char*>(&h), sizeof(h));
				os.write(reinterpret_cast<const char*>(&delay), sizeof(delay));
				// tele map
				w32((uint32_t)f.tele.size());
				for (const auto& kv : f.tele)
				{
					wstr(kv.first);
					const Var& v = kv.second;
					if (std::holds_alternative<int>(v))
					{
						w8((uint8_t)0);
						int32_t vi = (int32_t)std::get<int>(v);
						os.write(reinterpret_cast<const char*>(&vi), sizeof(vi));
					}
					else if (std::holds_alternative<float>(v))
					{
						w8((uint8_t)1);
						float vf = std::get<float>(v);
						os.write(reinterpret_cast<const char*>(&vf), sizeof(vf));
					}
					else
					{
						w8((uint8_t)2);
						const std::string& s = std::get<std::string>(v);
						wstr(s);
					}
				}
				// p2d
				w32((uint32_t)f.p2d.size());
				for (const auto& kv : f.p2d)
				{
					wstr(kv.first);
					wf(kv.second.x);
					wf(kv.second.y);
				}
				// p3d
				w32((uint32_t)f.p3d.size());
				for (const auto& kv : f.p3d)
				{
					wstr(kv.first);
					wf(kv.second.x);
					wf(kv.second.y);
					wf(kv.second.z);
				}
				// t3d
				w32((uint32_t)f.t3d.size());
				for (const auto& kv : f.t3d)
				{
					wstr(kv.first);
					const Transform3D& t = kv.second;
					wf(t.pos.x);
					wf(t.pos.y);
					wf(t.pos.z);
					wf(t.rot_deg.x);
					wf(t.rot_deg.y);
					wf(t.rot_deg.z);
					wf(t.scale.x);
					wf(t.scale.y);
					wf(t.scale.z);
				}
				// events
				w32((uint32_t)f.events.size());
				for (const auto& e : f.events)
				{
					wstr(e.name);
					wf(e.color.x);
					wf(e.color.y);
					wf(e.color.z);
				}
				// Optional bitmap (raw BGRA or PNG/JPEG depending on bmp_compression)
				uint8_t				 hasBmp = 0;
				std::vector<uint8_t> pixels;
				int					 stride = 0;
				int					 bw = w, bh = h;
				HBITMAP				 srcBmp = f.bmp;
				uint8_t				 compressionMethod = (uint8_t)bmp_compression;
				if (includeBitmaps)
				{
					if (!srcBmp && video_mode)
					{
						if (!decoded_cache_bmp && reader.Open(video_path) == S_OK)
						{ /* keep reader open */
						}
						HBITMAP	 hbmp = nullptr;
						int		 rw = 0, rh = 0;
						uint64_t idx = (uint64_t)i;
						if (frame_dur_hns == 0)
							frame_dur_hns = (uint64_t)(10'000'000LL / (video_fps > 0 ? video_fps : 30));
						if (SUCCEEDED(reader.DecodeFrame(idx, frame_dur_hns, hbmp, rw, rh)))
						{
							srcBmp = hbmp;
							bw = rw;
							bh = rh;
						}
					}
					if (srcBmp && ExtractBGRA(srcBmp, bw, bh, pixels, stride))
					{
						hasBmp = 1;
						if (bmp_compression != BitmapCompression::RawBGRA)
						{
							std::vector<uint8_t> encoded;
							if (EncodeBitmap(pixels, bw, bh, stride, bmp_compression, jpeg_quality, encoded))
							{
								pixels.swap(encoded);
							}
							else
							{
								compressionMethod = (uint8_t)BitmapCompression::RawBGRA; // fallback to raw
							}
						}
					}
				}
				w8(hasBmp);
				if (hasBmp)
				{
					w8(compressionMethod); // method byte (version >=2)
					int32_t wimg = bw, himg = bh;
					os.write(reinterpret_cast<const char*>(&wimg), sizeof(wimg));
					os.write(reinterpret_cast<const char*>(&himg), sizeof(himg));
					uint32_t sz = (uint32_t)pixels.size();
					w32(sz);
					if (sz)
						os.write(reinterpret_cast<const char*>(pixels.data()), sz);
				}
				// Cleanup temporary decoded bitmap if we created one
				if (includeBitmaps && srcBmp && srcBmp != f.bmp)
				{
					DeleteObject(srcBmp);
				}
				if (!os)
				{
					EndProgress();
					return false;
				}
				if ((i % 25) == 0)
				{
					progress_current = (int)i;
					PumpProgress();
				}
			}
			// Embed MP4 video into the TLM file
			auto fileSize = [&](const std::wstring& p) -> uint64_t {
				WIN32_FILE_ATTRIBUTE_DATA fad{};
				if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad))
					return 0ULL;
				ULARGE_INTEGER li;
				li.LowPart = fad.nFileSizeLow;
				li.HighPart = fad.nFileSizeHigh;
				return li.QuadPart;
				};

			bool	 needReencode = !writer_active_this_session; // writer never ran so temp.mp4 missing or empty
			uint64_t tempSize = fileSize(video_path);
			if (writer_active_this_session && tempSize < 1024ULL)
			{ // suspiciously tiny file, try re-encode fallback
				needReencode = true;
			}

			std::wstring sourceVideo = video_path;
			std::wstring tempReencodePath = L"temp_reencode.mp4";
			bool		 createdTemp = false;

			if (needReencode)
			{
				// Re-encode MP4 from any retained bitmaps (frames with bmp != nullptr)
				ReencodeVideo(tempReencodePath);
				sourceVideo = tempReencodePath;
				createdTemp = true;
			}

			// Append video data to TLM
			uint64_t vidSz = fileSize(sourceVideo);
			w64(vidSz);
			if (vidSz > 0)
			{
				std::ifstream vin(sourceVideo, std::ios::binary);
				if (vin)
				{
					// Copy in chunks
					char buf[8192];
					while (vin.read(buf, sizeof(buf)))
					{
						os.write(buf, vin.gcount());
					}
					if (vin.gcount() > 0)
					{
						os.write(buf, vin.gcount());
					}
				}
			}

			if (createdTemp)
			{
				DeleteFileW(tempReencodePath.c_str());
			}

			EndProgress();
			return true;
		}

		// Save only a subset of frames [startIdx, endIdx] inclusive to a telemetry file (.tlm).
		// Video export is intentionally omitted here; this function focuses on telemetry-only export.
		bool SaveTelemetryRange(const std::wstring& path, size_t startIdx, size_t endIdx, bool includeBitmaps = false)
		{
			if (frames.empty() || startIdx >= frames.size())
				return false;
			if (endIdx >= frames.size())
				endIdx = frames.size() - 1;
			if (startIdx > endIdx)
				return false;
			std::ofstream os(path, std::ios::binary);
			if (!os)
				return false;
			BeginProgress(L"Exporting Range", (int)(endIdx - startIdx + 1));
			auto w32 = [&](uint32_t v) { os.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
			auto w64 = [&](uint64_t v) { os.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
			auto wf = [&](float v) { os.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
			auto w8 = [&](uint8_t v) { os.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
			auto wstr = [&](const std::string& s) {
				uint32_t n = (uint32_t)s.size();
				w32(n);
				if (n)
					os.write(s.data(), n);
				};
			uint32_t magic = 0x594D4C54; // 'TLMY'
			uint32_t version = 5;		 // unified header; range export sets offset=0 and provides trimmed mp4
			w32(magic);
			w32(version);
			w64((uint64_t)0); // frame_index_offset always 0 when exporting trimmed video subset
			w64((uint64_t)(endIdx - startIdx + 1));
			for (size_t i = startIdx, outi = 0; i <= endIdx; ++i, ++outi)
			{
				const Frame& f = frames[i];
				int32_t		 w = f.width, h = f.height;
				int32_t		 delay = f.delay_ms;
				os.write(reinterpret_cast<const char*>(&w), sizeof(w));
				os.write(reinterpret_cast<const char*>(&h), sizeof(h));
				os.write(reinterpret_cast<const char*>(&delay), sizeof(delay));
				// tele
				w32((uint32_t)f.tele.size());
				for (const auto& kv : f.tele)
				{
					wstr(kv.first);
					const Var& v = kv.second;
					if (std::holds_alternative<int>(v))
					{
						w8((uint8_t)0);
						int32_t vi = (int32_t)std::get<int>(v);
						os.write(reinterpret_cast<const char*>(&vi), sizeof(vi));
					}
					else if (std::holds_alternative<float>(v))
					{
						w8((uint8_t)1);
						float vf = std::get<float>(v);
						os.write(reinterpret_cast<const char*>(&vf), sizeof(vf));
					}
					else
					{
						w8((uint8_t)2);
						const std::string& s = std::get<std::string>(v);
						wstr(s);
					}
				}
				// p2d
				w32((uint32_t)f.p2d.size());
				for (const auto& kv : f.p2d)
				{
					wstr(kv.first);
					wf(kv.second.x);
					wf(kv.second.y);
				}
				// p3d
				w32((uint32_t)f.p3d.size());
				for (const auto& kv : f.p3d)
				{
					wstr(kv.first);
					wf(kv.second.x);
					wf(kv.second.y);
					wf(kv.second.z);
				}
				// t3d
				w32((uint32_t)f.t3d.size());
				for (const auto& kv : f.t3d)
				{
					wstr(kv.first);
					const Transform3D& t = kv.second;
					wf(t.pos.x);
					wf(t.pos.y);
					wf(t.pos.z);
					wf(t.rot_deg.x);
					wf(t.rot_deg.y);
					wf(t.rot_deg.z);
					wf(t.scale.x);
					wf(t.scale.y);
					wf(t.scale.z);
				}
				// events
				w32((uint32_t)f.events.size());
				for (const auto& e : f.events)
				{
					wstr(e.name);
					wf(e.color.x);
					wf(e.color.y);
					wf(e.color.z);
				}
				// Optional bitmap
				uint8_t				 hasBmp = 0;
				std::vector<uint8_t> pixels;
				int					 stride = 0;
				int					 bw = w, bh = h;
				HBITMAP				 srcBmp = f.bmp;
				uint8_t				 compressionMethod = (uint8_t)bmp_compression;
				if (includeBitmaps)
				{
					if (!srcBmp && video_mode)
					{
						if (!decoded_cache_bmp && reader.Open(video_path) == S_OK)
						{ /* keep reader open */
						}
						HBITMAP	 hbmp = nullptr;
						int		 rw = 0, rh = 0;
						uint64_t idx = (uint64_t)i;
						if (frame_dur_hns == 0)
							frame_dur_hns = (uint64_t)(10'000'000LL / (video_fps > 0 ? video_fps : 30));
						if (SUCCEEDED(reader.DecodeFrame(idx, frame_dur_hns, hbmp, rw, rh)))
						{
							srcBmp = hbmp;
							bw = rw;
							bh = rh;
						}
					}
					if (srcBmp && ExtractBGRA(srcBmp, bw, bh, pixels, stride))
					{
						hasBmp = 1;
						if (bmp_compression != BitmapCompression::RawBGRA)
						{
							std::vector<uint8_t> encoded;
							if (EncodeBitmap(pixels, bw, bh, stride, bmp_compression, jpeg_quality, encoded))
							{
								pixels.swap(encoded);
							}
							else
							{
								compressionMethod = (uint8_t)BitmapCompression::RawBGRA;
							}
						}
					}
				}
				w8(hasBmp);
				if (hasBmp)
				{
					w8(compressionMethod);
					int32_t wimg = bw, himg = bh;
					os.write(reinterpret_cast<const char*>(&wimg), sizeof(wimg));
					os.write(reinterpret_cast<const char*>(&himg), sizeof(himg));
					uint32_t sz = (uint32_t)pixels.size();
					w32(sz);
					if (sz)
						os.write(reinterpret_cast<const char*>(pixels.data()), sz);
					if (includeBitmaps && srcBmp && srcBmp != f.bmp)
					{
						DeleteObject(srcBmp);
					}
				}
				if (!os)
				{
					EndProgress();
					return false;
				}
				if (((outi) % 25) == 0)
				{
					progress_current = (int)outi;
					PumpProgress();
				}
			}
			// Trimmed MP4 export (embedded)
			std::wstring tempRangeMp4 = L"temp_range.mp4";
			bool		 wroteVideo = false;
			if (video_mode && !video_path.empty())
			{
				// Determine dimensions from first frame in range (decode if needed)
				int rw = 0, rh = 0;
				for (size_t i = startIdx; i <= endIdx; ++i)
				{
					if (frames[i].bmp)
					{
						rw = frames[i].width;
						rh = frames[i].height;
						break;
					}
				}
				HBITMAP tmpFirst = nullptr;
				int		tmpW = 0, tmpH = 0;
				if (rw == 0 || rh == 0)
				{
					if (frame_dur_hns == 0)
						frame_dur_hns = reader.EstimatedFrameDurationHns();
					if (SUCCEEDED(reader.DecodeFrame((uint64_t)startIdx, frame_dur_hns, tmpFirst, tmpW, tmpH))
						&& tmpFirst)
					{
						rw = tmpW;
						rh = tmpH;
					}
				}
				if (rw > 0 && rh > 0)
				{
					MfMp4Writer subsetWriter;
					if (SUCCEEDED(
						subsetWriter.Init(tempRangeMp4, rw, rh, video_fps, video_bitrate, ultra_sharp_enabled)))
					{
						uint64_t outIdx = 0;
						for (size_t i = startIdx; i <= endIdx; ++i)
						{
							HBITMAP srcBmp = frames[i].bmp;
							int		w = frames[i].width, h = frames[i].height;
							HBITMAP decodedBmp = nullptr;
							int		dw = 0, dh = 0;
							if (!srcBmp)
							{
								if (frame_dur_hns == 0)
									frame_dur_hns = reader.EstimatedFrameDurationHns();
								if (SUCCEEDED(reader.DecodeFrame((uint64_t)i, frame_dur_hns, decodedBmp, dw, dh))
									&& decodedBmp)
								{
									srcBmp = decodedBmp;
									w = dw;
									h = dh;
								}
							}
							std::vector<uint8_t> px;
							int					 stride = 0;
							if (srcBmp && ExtractBGRA(srcBmp, w, h, px, stride))
							{
								subsetWriter.WriteFrame(px.data(), stride, w, h, outIdx++);
							}
							if (decodedBmp)
							{
								DeleteObject(decodedBmp);
								decodedBmp = nullptr;
							}
						}
						subsetWriter.Finalize();
						wroteVideo = true;
					}
					if (tmpFirst)
					{
						DeleteObject(tmpFirst);
						tmpFirst = nullptr;
					}
				}
			}

			// Append video data to TLM
			uint64_t vidSz = 0;
			if (wroteVideo)
			{
				WIN32_FILE_ATTRIBUTE_DATA fad{};
				if (GetFileAttributesExW(tempRangeMp4.c_str(), GetFileExInfoStandard, &fad))
				{
					ULARGE_INTEGER li;
					li.LowPart = fad.nFileSizeLow;
					li.HighPart = fad.nFileSizeHigh;
					vidSz = li.QuadPart;
				}
			}
			w64(vidSz);
			if (vidSz > 0)
			{
				std::ifstream vin(tempRangeMp4, std::ios::binary);
				if (vin)
				{
					char buf[8192];
					while (vin.read(buf, sizeof(buf)))
					{
						os.write(buf, vin.gcount());
					}
					if (vin.gcount() > 0)
						os.write(buf, vin.gcount());
				}
			}
			if (wroteVideo)
			{
				DeleteFileW(tempRangeMp4.c_str());
			}
			EndProgress();
			return true;
		}

		~Viewer()
		{
			StopAsyncWorker();
			if (hDecodeEvent)
			{
				CloseHandle(hDecodeEvent);
				hDecodeEvent = nullptr;
			}
			for (auto& b : preloaded_video_frames)
				if (b)
					DeleteObject(b);
			preloaded_video_frames.clear();
			if (async_decoded_bmp)
			{
				DeleteObject(async_decoded_bmp);
				async_decoded_bmp = nullptr;
			}
			// Remove leftover temp.mp4 if it exists and was never renamed (avoid deleting user-loaded video)
			if (!video_path.empty())
			{
				// Heuristic: original temp file name exactly "temp.mp4" or ends with "\temp.mp4"
				std::wstring lower = video_path;
				for (auto& ch : lower)
					ch = (wchar_t)towlower(ch);
				if (lower.size() >= 8 && (lower == L"temp.mp4" || lower.rfind(L"\\temp.mp4") == lower.size() - 9))
				{
					// Ensure writer finalized so file handle released
					if (writer_inited)
						FinalizeVideo();
					DeleteFileW(video_path.c_str());
				}
			}
		}

		// Load previously saved telemetry file. Replaces current frames.
		// New: Load telemetry only (.tlm). Video (.mp4) must be loaded via LoadVideo separately.
		bool LoadTelemetry(const std::wstring& path)
		{
			if (writer_inited)
			{
				FinalizeVideo();
			}
			std::ifstream is(path, std::ios::binary);
			if (!is)
				return false;
			BeginProgress(L"Loading Telemetry", 0); // indeterminate until frame count known
			auto r32 = [&]() {
				uint32_t v = 0;
				is.read(reinterpret_cast<char*>(&v), sizeof(v));
				return v;
				};
			auto r64 = [&]() {
				uint64_t v = 0;
				is.read(reinterpret_cast<char*>(&v), sizeof(v));
				return v;
				};
			auto rf = [&]() {
				float v = 0.f;
				is.read(reinterpret_cast<char*>(&v), sizeof(v));
				return v;
				};
			auto r8 = [&]() {
				uint8_t v = 0;
				is.read(reinterpret_cast<char*>(&v), sizeof(v));
				return v;
				};
			auto rstr = [&]() {
				uint32_t	n = r32();
				std::string s;
				s.resize(n);
				if (n)
					is.read(&s[0], n);
				return s;
				};
			// Support legacy files without header, and v2/v3/v4 with header.
			uint32_t	   magic = 0;
			uint32_t	   version = 0;
			uint64_t	   nframes = 0;
			uint64_t	   offset = 0;
			std::streampos startPos = is.tellg();
			magic = r32();
			version = r32();
			if (magic == 0x594D4C54 && (version >= 1 && version <= 5))
			{
				if (version >= 3)
				{
					offset = r64(); // frame_index_offset stored
				}
				nframes = r64();
			}
			else
			{
				// Legacy: first 8 bytes is frame count (we already consumed 8 of them partially)
				is.clear();
				is.seekg(startPos);
				nframes = r64();
				magic = 0;
				version = 0;
				offset = 0;
			}
			frame_index_offset = (size_t)offset;
			progress_total = (int)nframes; // switch to determinate
			progress_current = 0;
			PumpProgress();
			std::vector<Frame> out;
			out.reserve((size_t)nframes);
			for (uint64_t i = 0; i < nframes; ++i)
			{
				Frame	f{};
				int32_t w = 0, h = 0, delay = 0;
				is.read(reinterpret_cast<char*>(&w), sizeof(w));
				is.read(reinterpret_cast<char*>(&h), sizeof(h));
				is.read(reinterpret_cast<char*>(&delay), sizeof(delay));
				f.width = w;
				f.height = h;
				f.delay_ms = delay;
				// tele
				uint32_t tc = r32();
				for (uint32_t k = 0; k < tc; ++k)
				{
					std::string key = rstr();
					uint8_t		tag = r8();
					if (tag == 0)
					{
						int32_t vi = 0;
						is.read(reinterpret_cast<char*>(&vi), sizeof(vi));
						f.tele[key] = (int)vi;
					}
					else if (tag == 1)
					{
						float vf = rf();
						f.tele[key] = vf;
					}
					else
					{
						std::string s = rstr();
						f.tele[key] = s;
					}
				}
				// p2d
				uint32_t pc = r32();
				for (uint32_t k = 0; k < pc; ++k)
				{
					std::string key = rstr();
					float		x = rf(), y = rf();
					f.p2d[key] = Vec2f{ x, y };
				}
				// p3d
				uint32_t p3c = r32();
				for (uint32_t k = 0; k < p3c; ++k)
				{
					std::string key = rstr();
					float		x = rf(), y = rf(), z = rf();
					f.p3d[key] = Vec3f{ x, y, z };
				}
				// t3d
				uint32_t t3c = r32();
				for (uint32_t k = 0; k < t3c; ++k)
				{
					std::string key = rstr();
					Transform3D t{};
					t.pos.x = rf();
					t.pos.y = rf();
					t.pos.z = rf();
					t.rot_deg.x = rf();
					t.rot_deg.y = rf();
					t.rot_deg.z = rf();
					t.scale.x = rf();
					t.scale.y = rf();
					t.scale.z = rf();
					f.t3d[key] = t;
				}
				// events
				if (version >= 5)
				{
					uint32_t ec = r32();
					for (uint32_t k = 0; k < ec; ++k)
					{
						std::string name = rstr();
						float		r = rf(), g = rf(), b = rf();
						f.events.push_back({ name, { r, g, b } });
					}
				}
				uint8_t hasBmp = r8();
				if (hasBmp)
				{
					uint8_t compressionMethod = (version >= 2) ? r8() : (uint8_t)BitmapCompression::RawBGRA;
					int32_t wimg = 0, himg = 0;
					is.read(reinterpret_cast<char*>(&wimg), sizeof(wimg));
					is.read(reinterpret_cast<char*>(&himg), sizeof(himg));
					uint32_t			 sz = r32();
					std::vector<uint8_t> pixels;
					pixels.resize(sz);
					if (sz)
						is.read(reinterpret_cast<char*>(pixels.data()), sz);
					if (!is)
						return false;
					if (compressionMethod == (uint8_t)BitmapCompression::RawBGRA)
					{
						HDC		   hdc = GetDC(nullptr);
						BITMAPINFO bi{};
						bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
						bi.bmiHeader.biWidth = wimg;
						bi.bmiHeader.biHeight = -himg;
						bi.bmiHeader.biPlanes = 1;
						bi.bmiHeader.biBitCount = 32;
						bi.bmiHeader.biCompression = BI_RGB;
						void* dibBits = nullptr;
						HBITMAP hbmp = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
						if (hbmp && dibBits && !pixels.empty())
						{
							size_t rowBytes = (size_t)wimg * 4;
							for (int y = 0; y < himg; ++y)
							{
								memcpy(((BYTE*)dibBits) + y * rowBytes, pixels.data() + y * rowBytes, rowBytes);
							}
							f.bmp = hbmp;
							f.width = wimg;
							f.height = himg;
						}
						else
						{
							if (hbmp)
								DeleteObject(hbmp);
						}
						ReleaseDC(nullptr, hdc);
					}
					else
					{
						HBITMAP hbmp = DecodeBitmap(pixels, wimg, himg);
						if (hbmp)
						{
							f.bmp = hbmp;
							f.width = wimg;
							f.height = himg;
						}
					}
				}
				out.push_back(std::move(f));
				if (!is)
				{
					EndProgress();
					return false;
				}
				if ((i % 50ULL) == 0ULL)
				{
					progress_current = (int)i;
					PumpProgress();
				}
			}
			LoadFrames(out);
			if (decoded_cache_bmp)
			{
				DeleteObject(decoded_cache_bmp);
				decoded_cache_bmp = nullptr;
				decoded_cache_idx = (size_t)-1;
			}
			// Clear frame cache on new telemetry load to prevent stale bitmap reuse.
			for (auto& entry : frame_cache)
			{
				if (entry.bmp)
					DeleteObject(entry.bmp);
			}
			frame_cache.clear();
			// Clear any previous full-video preload frames since telemetry set changed
			for (auto& b : preloaded_video_frames)
				if (b)
					DeleteObject(b);
			preloaded_video_frames.clear();
			preloaded_video_w = preloaded_video_h = 0;
			writer_inited = false;
			reader.Close(); // recording ended; playback will start if mp4 found
			// Clear selection
			selection_anchor = (size_t)-1;
			selection_start = (size_t)-1;
			selection_end = (size_t)-1;

			// Check for embedded MP4 (Version 4+)
			bool loadedEmbedded = false;
			if (version >= 4)
			{
				uint64_t vidSz = r64();
				if (vidSz > 0)
				{
					// Extract to temp file
					std::wstring  tempVid = L"temp_loaded.mp4";
					std::ofstream vos(tempVid, std::ios::binary);
					if (vos)
					{
						// Copy from 'is' to 'vos'
						char	 buf[8192];
						uint64_t remain = vidSz;
						while (remain > 0 && is)
						{
							uint64_t toRead = std::min<uint64_t>(remain, sizeof(buf));
							is.read(buf, toRead);
							vos.write(buf, toRead);
							remain -= toRead;
						}
						vos.close();
						if (LoadVideo(tempVid))
						{
							loadedEmbedded = true;
						}
					}
				}
			}

			if (!loadedEmbedded)
			{
				// Auto-load matching .mp4 if present (same stem as telemetry file)
				std::wstring mp4Path = path;
				size_t		 dot = mp4Path.find_last_of(L'.');
				if (dot != std::wstring::npos)
				{
					mp4Path = mp4Path.substr(0, dot) + L".mp4";
					if (GetFileAttributesW(mp4Path.c_str()) != INVALID_FILE_ATTRIBUTES)
					{
						LoadVideo(mp4Path); // ignore failure silently
					}
				}
			}
			if (video_mode && !decoder_warmed)
			{
				PrewarmDecoder(4);
			}
			EndProgress();
			return true;
		}

		// Load external MP4 video independently. Returns true on success.
		bool LoadVideo(const std::wstring& mp4Path)
		{
			if (GetFileAttributesW(mp4Path.c_str()) == INVALID_FILE_ATTRIBUTES)
				return false;
			reader.Close();
			if (decoded_cache_bmp)
			{
				DeleteObject(decoded_cache_bmp);
				decoded_cache_bmp = nullptr;
				decoded_cache_idx = (size_t)-1;
			}
			// Free any existing full preload bitmaps before loading new video
			for (auto& b : preloaded_video_frames)
				if (b)
					DeleteObject(b);
			preloaded_video_frames.clear();
			preloaded_video_w = preloaded_video_h = 0;
			video_path = mp4Path;
			video_mode = true;
			writer_inited = false;
			HRESULT hr = reader.Open(video_path);
			if (FAILED(hr))
			{
				video_mode = false;
				return false;
			}
			// Prefer actual file frame duration if available.
			uint64_t est = reader.EstimatedFrameDurationHns();
			frame_dur_hns = est ? est : (uint64_t)(10'000'000LL / (video_fps > 0 ? video_fps : 30));
			BeginProgress(full_video_preload_enabled ? L"Preloading Video" : L"Initializing Video", 0);
			if (full_video_preload_enabled)
			{
				uint64_t fi = 0;
				for (;; ++fi)
				{
					HBITMAP bmp = nullptr;
					int		bw = 0, bh = 0;
					HRESULT hrDec = reader.DecodeFrameSequential(fi, bmp, bw, bh);
					if (SUCCEEDED(hrDec) && bmp)
					{
						if (fi == 0)
						{
							decoded_cache_bmp = bmp;
							decoded_cache_idx = 0;
							decoded_w = bw;
							decoded_h = bh;
							preloaded_video_w = bw;
							preloaded_video_h = bh;
						}
						preloaded_video_frames.push_back(bmp);
					}
					else
					{
						if (bmp)
							DeleteObject(bmp);
						break;
					}
					if ((fi % 50ULL) == 0ULL)
					{
						progress_total = (int)fi + 1;
						progress_current = (int)fi;
						PumpProgress();
					}
					if (fi > 200000)
						break; // safety cap
				}
				progress_current = (int)preloaded_video_frames.size();
				progress_total = progress_current;
				PumpProgress();
			}
			EndProgress();
			if (!full_video_preload_enabled && async_mode_enabled)
			{
				StartAsyncWorker();
			}
			return true;
		}

	private:
		std::vector<EventData> pending_events;
		int					   max_events_per_frame = 0;
		size_t				   max_event_name_length = 0;

		// Minimal inline Media Foundation writer/reader for top-down BGRA frames.
		static void MFEnsureStarted()
		{
			static bool started = false;
			static bool avrt_preloaded = false; // ensure avrt.dll loads before first scrub to avoid hitch
			if (!started)
			{
				// Initialize COM (ignore mode change) and MF once per process
				HRESULT hr1 = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
				(void)hr1;
				MFStartup(MF_VERSION, MFSTARTUP_FULL);
				started = true;
				if (!avrt_preloaded)
				{
					LoadLibraryW(L"avrt.dll");
					avrt_preloaded = true;
				}
			}
		}

		class MfMp4Writer
		{
		public:
			MfMp4Writer() {}
			~MfMp4Writer() { Finalize(); }
			uint64_t FrameDurationHns() const { return frameDur; }
			HRESULT	 Init(
				const std::wstring& path, int w, int h, int fps, UINT32 avgBitrate = 8000000, bool ultraSharp = false)
			{
				MFEnsureStarted();
				width = (UINT32)w;
				height = (UINT32)h;
				frameDur = (uint64_t)(10'000'000LL / (fps > 0 ? fps : 30));
				Microsoft::WRL::ComPtr<IMFAttributes> attrs;
				HRESULT								  hr = MFCreateAttributes(&attrs, 2);
				if (SUCCEEDED(hr))
					hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
				// MF_LOW_LATENCY is not available on older Windows SDKs; skip setting it if unavailable
				// This attribute is optional and only hints low-latency behavior.
#if defined(NTDDI_VERSION) && defined(NTDDI_WIN8) && (NTDDI_VERSION >= NTDDI_WIN8)
				if (SUCCEEDED(hr))
					hr = attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
#endif
				if (FAILED(hr))
					return hr;
				Microsoft::WRL::ComPtr<IMFSinkWriter> sw;
				hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs.Get(), &sw);
				if (FAILED(hr))
					return hr;
				Microsoft::WRL::ComPtr<IMFMediaType> outType;
				hr = MFCreateMediaType(&outType);
				if (SUCCEEDED(hr))
					hr = outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
				if (SUCCEEDED(hr))
					hr = outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
				if (SUCCEEDED(hr))
					hr = outType->SetUINT32(MF_MT_AVG_BITRATE, avgBitrate);
				if (SUCCEEDED(hr))
					hr = outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
				if (SUCCEEDED(hr))
					hr = MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, width, height);
				if (SUCCEEDED(hr))
					hr = MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, (UINT32)std::max(1, fps), 1);
				if (SUCCEEDED(hr))
					hr = MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
				// Prefer High H.264 profile for efficiency (always)
				if (SUCCEEDED(hr))
					hr = outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
				if (FAILED(hr))
					return hr;
				DWORD si = 0;
				hr = sw->AddStream(outType.Get(), &si);
				if (FAILED(hr))
					return hr;
				Microsoft::WRL::ComPtr<IMFMediaType> inType;
				hr = MFCreateMediaType(&inType);
				if (SUCCEEDED(hr))
					hr = inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
				if (SUCCEEDED(hr))
					hr = inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
				if (SUCCEEDED(hr))
					hr = inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
				if (SUCCEEDED(hr))
					hr = MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width, height);
				if (SUCCEEDED(hr))
					hr = MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, (UINT32)std::max(1, fps), 1);
				if (SUCCEEDED(hr))
					hr = MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
				if (FAILED(hr))
					return hr;
				hr = sw->SetInputMediaType(si, inType.Get(), nullptr);
				if (FAILED(hr))
					return hr;
				// Advanced encoder tuning via ICodecAPI (must occur before BeginWriting to take effect reliably)
#if defined(__ICodecAPI_INTERFACE_DEFINED__)
				{
					Microsoft::WRL::ComPtr<ICodecAPI> codec;
					if (SUCCEEDED(sw->GetServiceForStream(si, GUID_NULL, IID_PPV_ARGS(&codec))))
					{
						VARIANT val;
						VariantInit(&val);
						// Favor Peak Constrained VBR for quality at target size by default
						if (!ultraSharp)
						{
							val.vt = VT_UI4;
							val.ulVal = eAVEncCommonRateControlMode_PeakConstrainedVBR;
							codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &val);
							val.vt = VT_UI4;
							val.ulVal = avgBitrate;
							codec->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &val);
							// Cap peak bitrate slightly above mean
							val.vt = VT_UI4;
							val.ulVal = (UINT32)(avgBitrate * 12 / 10);
							codec->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &val);
							// Bias towards quality vs speed
							val.vt = VT_UI4;
							val.ulVal = 25; // lower is higher quality
							codec->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &val);
						}
						else
						{
							val.vt = VT_UI4;
							val.ulVal = eAVEncCommonRateControlMode_Quality;
							codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &val);
							val.vt = VT_UI4;
							val.ulVal = 100;
							codec->SetValue(&CODECAPI_AVEncCommonQuality, &val);
						}
						// Enable CABAC entropy coding
						val.vt = VT_BOOL;
						val.boolVal = VARIANT_TRUE;
						codec->SetValue(&CODECAPI_AVEncH264CABACEnable, &val);
						// Longer GOP helps compression (trade-off with random access)
						val.vt = VT_UI4;
						val.ulVal = 120; // ~4s at 30fps
						codec->SetValue(&CODECAPI_AVEncMPVGOPSize, &val);
						// Encourage B-frames and a few reference frames where supported
						val.vt = VT_UI4;
						val.ulVal = 2;
						codec->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &val);
						val.vt = VT_UI4;
						val.ulVal = 4;
						codec->SetValue(&CODECAPI_AVEncH264MaxNumRefFrame, &val);
						// Set H.264 level if accepted (helps encoders pick better toolsets)
						val.vt = VT_UI4;
						val.ulVal = eAVEncH264VLevel4_1;
						codec->SetValue(&CODECAPI_AVEncH264VLevel, &val);
						VariantClear(&val);
					}
				}
#endif // __ICodecAPI_INTERFACE_DEFINED__
				hr = sw->BeginWriting();
				if (FAILED(hr))
					return hr;
				sink = sw;
				streamIndex = si;
				begun = true;
				return S_OK;
			}
			// Expects top-down BGRA data; we flip to bottom-up for encoder stability.
			HRESULT WriteFrame(const uint8_t* bgra, int strideBytes, int w, int h, uint64_t frameIndex)
			{
				if (!begun || !sink)
					return E_FAIL;
				if ((UINT32)w != width || (UINT32)h != height)
					return E_INVALIDARG;
				const DWORD							   bufSize = width * height * 4;
				Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
				HRESULT								   hr = MFCreateMemoryBuffer(bufSize, &buffer);
				if (FAILED(hr))
					return hr;
				BYTE* dst = nullptr;
				DWORD maxLen = 0, curLen = 0;
				hr = buffer->Lock(&dst, &maxLen, &curLen);
				if (FAILED(hr))
					return hr;
				// Vertical flip: write bottom-up for MF RGB32 input
				const BYTE* src = bgra;
				for (UINT32 y = 0; y < height; ++y)
				{
					const BYTE* srcRow = src + (height - 1 - y) * strideBytes;
					BYTE* dstRow = dst + y * width * 4;
					memcpy(dstRow, srcRow, width * 4);
				}
				buffer->Unlock();
				buffer->SetCurrentLength(bufSize);
				Microsoft::WRL::ComPtr<IMFSample> sample;
				hr = MFCreateSample(&sample);
				if (FAILED(hr))
					return hr;
				hr = sample->AddBuffer(buffer.Get());
				if (FAILED(hr))
					return hr;
				const LONGLONG pts = (LONGLONG)(frameIndex * frameDur);
				sample->SetSampleTime(pts);
				sample->SetSampleDuration((LONGLONG)frameDur);
				return sink->WriteSample(streamIndex, sample.Get());
			}
			HRESULT Finalize()
			{
				if (sink)
				{
					sink->Finalize();
					sink.Reset();
				}
				begun = false;
				return S_OK;
			}

		private:
			Microsoft::WRL::ComPtr<IMFSinkWriter> sink;
			DWORD								  streamIndex = 0;
			UINT32								  width = 0, height = 0;
			uint64_t							  frameDur = 0;
			bool								  begun = false;
		};

		class MfMp4Reader
		{
		public:
			MfMp4Reader() {}
			~MfMp4Reader() { Close(); }
			// Accessors for diagnostics
			HRESULT OpenHr() const { return open_hr; }
			HRESULT LastSeekHr() const { return last_seek_hr; }
			HRESULT LastSeqHr() const { return last_seq_hr; }
			// New: attempt timestamp seek to jump near desired frame quickly (reduces sequential decode cost on large
			// scrubs).
			HRESULT SeekToFrame(uint64_t frameIndex)
			{
				if (!reader)
					return E_FAIL;
				uint64_t	dur = EstimatedFrameDurationHns();
				uint64_t	ts = frameIndex * dur;
				PROPVARIANT var;
				PropVariantInit(&var);
				var.vt = VT_I8;
				var.hVal.QuadPart = (LONGLONG)ts;
				HRESULT hr = reader->SetCurrentPosition(GUID_NULL, var);
				PropVariantClear(&var);
				last_seek_hr = hr;
				if (SUCCEEDED(hr))
				{
					sequentialIndex = frameIndex;
				}
				return hr;
			}
			HRESULT Open(const std::wstring& path)
			{
				MFEnsureStarted();
				open_hr = E_FAIL;
				HRESULT									hr = E_FAIL;
				Microsoft::WRL::ComPtr<IMFSourceReader> rdr;
				// Attempt 1: hardware transforms + video processing (+ advanced when available)
				{
					Microsoft::WRL::ComPtr<IMFAttributes> attrs;
					hr = MFCreateAttributes(&attrs, 4);
					if (SUCCEEDED(hr))
						hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
					if (SUCCEEDED(hr))
						hr = attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
#ifdef MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING
					if (SUCCEEDED(hr))
						hr = attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
#endif
					if (SUCCEEDED(hr))
						hr = MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &rdr);
				}
				if (FAILED(hr))
				{
					// Attempt 2: video processing only
					Microsoft::WRL::ComPtr<IMFAttributes> attrs2;
					HRESULT								  hr2 = MFCreateAttributes(&attrs2, 2);
					if (SUCCEEDED(hr2))
						hr2 = attrs2->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
					if (SUCCEEDED(hr2))
						hr2 = MFCreateSourceReaderFromURL(path.c_str(), attrs2.Get(), &rdr);
					hr = hr2;
				}
				if (FAILED(hr))
				{
					// Attempt 3: no attributes
					HRESULT hr3 = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &rdr);
					hr = hr3;
				}
				open_hr = hr;
				if (FAILED(hr))
					return hr;
				Microsoft::WRL::ComPtr<IMFMediaType> out;
				hr = MFCreateMediaType(&out);
				if (SUCCEEDED(hr))
					hr = out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
				if (SUCCEEDED(hr))
					hr = out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
				if (SUCCEEDED(hr))
					hr = rdr->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, out.Get());
				if (FAILED(hr))
					return hr;
				Microsoft::WRL::ComPtr<IMFMediaType> cur;
				hr = rdr->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
				if (FAILED(hr))
					return hr;
				UINT32 w = 0, h = 0;
				MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h);
				width = w;
				height = h;
				// Query frame rate to derive frame duration if possible.
				UINT32 frN = 0, frD = 0;
				if (MFGetAttributeRatio(cur.Get(), MF_MT_FRAME_RATE, &frN, &frD) == S_OK && frN > 0 && frD > 0)
				{
					frameRateNum = frN;
					frameRateDen = frD;
				}
				reader = rdr;
				sourcePath = path;
				sequentialIndex = 0;
				return S_OK;
			}
			uint64_t EstimatedFrameDurationHns() const
			{
				if (frameRateNum > 0 && frameRateDen > 0)
				{
					return (uint64_t)(10'000'000LL * (int64_t)frameRateDen / (int64_t)frameRateNum);
				}
				return 10'000'000LL / 30; // fallback 30 fps
			}
			HRESULT DecodeFrame(uint64_t frameIndex, uint64_t /*hnsPerFrame*/, HBITMAP& outHbmp, int& outW, int& outH)
			{
				// Try seek when jump is large to avoid walking all intermediate samples.
				const uint64_t LARGE_JUMP = 60; // heuristic threshold (2 seconds at 30fps)
				if (frameIndex > sequentialIndex && (frameIndex - sequentialIndex) > LARGE_JUMP)
				{
					if (SUCCEEDED(SeekToFrame(frameIndex)))
					{
						// After seeking, read the next sample (should correspond or be near target frame).
						return DecodeFrameSequential(frameIndex, outHbmp, outW, outH);
					}
				}
				// Backward large jump: reopen & seek.
				if (frameIndex + LARGE_JUMP < sequentialIndex)
				{
					// Attempt seek first; if fails, fallback to reopen logic inside DecodeFrameSequential.
					if (SUCCEEDED(SeekToFrame(frameIndex)))
					{
						return DecodeFrameSequential(frameIndex, outHbmp, outW, outH);
					}
				}
				return DecodeFrameSequential(frameIndex, outHbmp, outW, outH);
			}
			// Fallback sequential decode when timestamp seeking fails or returns blank. Reads samples up to frameIndex.
			HRESULT DecodeFrameSequential(uint64_t frameIndex, HBITMAP& outHbmp, int& outW, int& outH)
			{
				if (!reader)
					return E_FAIL;
				if (frameIndex < sequentialIndex)
				{ // need to rewind
					// Reopen to reset reader state
					std::wstring pathCached = sourcePath;
					Close();
					HRESULT hr = Open(pathCached);
					if (FAILED(hr))
						return hr;
				}
				Microsoft::WRL::ComPtr<IMFSample> sample;
				for (; sequentialIndex <= frameIndex; ++sequentialIndex)
				{
					sample.Reset();
					DWORD	 si = 0, flags = 0;
					LONGLONG time = 0;
					HRESULT	 hr =
						reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &si, &flags, &time, &sample);
					last_seq_hr = hr;
					if (FAILED(hr))
						return hr;
					if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
						return MF_E_END_OF_STREAM;
					if (!sample)
					{
						--sequentialIndex;
						continue;
					}
				}
				if (!sample)
					return E_FAIL;
				Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
				HRESULT								   hrb = sample->ConvertToContiguousBuffer(&buf);
				if (FAILED(hrb))
					return hrb;
				BYTE* data = nullptr;
				DWORD maxLen = 0, curLen = 0;
				hrb = buf->Lock(&data, &maxLen, &curLen);
				if (FAILED(hrb))
					return hrb;
				BITMAPINFO bi{};
				bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				bi.bmiHeader.biWidth = (LONG)width;
				bi.bmiHeader.biHeight = -(LONG)height;
				bi.bmiHeader.biPlanes = 1;
				bi.bmiHeader.biBitCount = 32;
				bi.bmiHeader.biCompression = BI_RGB;
				void* dibBits = nullptr;
				HDC		hdc = GetDC(nullptr);
				HBITMAP hbmp = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
				ReleaseDC(nullptr, hdc);
				if (!hbmp)
				{
					buf->Unlock();
					return E_OUTOFMEMORY;
				}
				size_t rowBytes = (size_t)width * 4;
				for (UINT32 y = 0; y < height; ++y)
					memcpy(((BYTE*)dibBits) + y * rowBytes, data + y * rowBytes, rowBytes);
				buf->Unlock();
				outHbmp = hbmp;
				outW = (int)width;
				outH = (int)height;
				return S_OK;
			}
			void Close()
			{
				reader.Reset();
				width = height = 0;
			}

		private:
		private:
			Microsoft::WRL::ComPtr<IMFSourceReader> reader;
			UINT32									width = 0, height = 0;
			UINT32									frameRateNum = 0, frameRateDen = 0;
			std::wstring							sourcePath;
			uint64_t								sequentialIndex = 0;
			HRESULT									open_hr = E_FAIL;
			HRESULT									last_seek_hr = E_FAIL;
			HRESULT									last_seq_hr = E_FAIL;
		};
		// Data
		std::vector<Frame>									frames;
		std::map<std::string, std::vector<double>>			plot_data;
		std::map<std::string, std::vector<std::string>>		cat_data;
		std::map<std::string, std::vector<Vec2f>> point2d_data;
		std::map<std::string, std::vector<Vec3f>>			point3d_data;
		std::map<std::string, std::vector<Transform3D>>		transform3d_data;		struct Range2D
		{
			float minx, maxx, miny, maxy;
		};
		struct Range3D
		{
			float minx, maxx, miny, maxy, minz, maxz;
		};
		std::map<std::string, Range2D> range2d;
		std::map<std::string, Range3D> range3d;
		// Cached (min,max) range for numeric plot keys to avoid recomputing every paint.
		std::map<std::string, std::pair<double, double>> numeric_range;

		// Decoded frame ring cache (LRU-like) to avoid frequent reader.Close()/Open() cycles when scrubbing backwards.
		struct DecodedFrameCacheEntry
		{
			size_t	index;
			HBITMAP bmp;
			int		w;
			int		h;
			DWORD	tick;
		};
		std::deque<DecodedFrameCacheEntry> frame_cache;
		size_t							   frame_cache_capacity = 96; // ~3 seconds of history at 30 fps
		bool decoder_warmed = false; // set true after initial batch pre-decode to avoid first scrub hitch

		// State
		size_t current = 0;
		int	   scroll_pos = 0;
		double scroll_h = 0.0;
		double zoom_factor = 1.0; // >= 1

		double image_zoom = 1.0;
		double img_pos_x = 0;
		double img_pos_y = 0;
		bool   image_fit_done = false;

		// Spatial zoom for 2D/3D panels (>=1.0). Increases focus around current point
		double spatial_zoom = 1.0;

		// 3D view rotation (applies to 3D point panels)
		bool   mmb_rotating = false;
		double rot_yaw = 0.0;	// radians; mouse X -> yaw
		double rot_pitch = 0.0; // radians; mouse Y -> pitch
		// Search & pin feature state
		bool		search_active = false; // when true, WM_CHAR updates search_filter
		std::string search_filter;		   // lowercase substring
		struct LabelHit
		{
			RECT		rc;
			std::string key;
			enum Type
			{
				Numeric,
				Categorical,
				Point2D,
				Point3D,
				Transform
			} type;
		};
		std::vector<LabelHit> label_hits;  // rebuilt each paint
		std::set<std::string> pinned_keys; // keys pinned to top ordering
		struct PinHit
		{
			RECT		rc;
			std::string key;
		}; // clickable pin icon
		std::vector<PinHit> pin_hits;

		// Resize hit regions for spatial (2D/3D) panels
		struct ResizeHit
		{
			RECT		rc; // small strip along bottom edge
			std::string key;
			bool is3D = false;
			bool pinned = false;
			bool isTimelineNumeric = false; // true for timeline numeric graphs
			bool isTimelineCategorical = false; // true for timeline categorical graphs
		};
		std::vector<ResizeHit> resize_hits;

		// Hit regions for spatial panel dragging (exclude margins for accurate panning)
		struct SpatialHit
		{
			RECT		rc; // client coords of the drawable area (inside margins)
			std::string key;
			bool is3D = false;
			int panelSize = 0; // size of the panel (for coordinate conversion)
			int margin = 0;
		};
		std::vector<SpatialHit> spatial_hits;

		struct Quat
		{
			double w, x, y, z;
		};
		static Quat qIdentity() { return Quat{ 1, 0, 0, 0 }; }
		static Quat qMul(const Quat& a, const Quat& b)
		{
			return Quat{ a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z, a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
				a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w };
		}
		static Quat qFromAxisAngle(double ax, double ay, double az, double ang)
		{
			double l = std::sqrt(ax * ax + ay * ay + az * az);
			if (l <= 1e-12)
				return qIdentity();
			ax /= l;
			ay /= l;
			az /= l;
			double h = ang * 0.5;
			double s = std::sin(h);
			return Quat{ std::cos(h), ax * s, ay * s, az * s };
		}
		static void qNormalize(Quat& q)
		{
			double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
			if (n > 1e-12)
			{
				q.w /= n;
				q.x /= n;
				q.y /= n;
				q.z /= n;
			}
			else
			{
				q = qIdentity();
			}
		}
		static void qRotateVec(const Quat& q, double& x, double& y, double& z)
		{
			// v' = q * (0,v) * q^{-1}
			Quat v{ 0, x, y, z };
			Quat qi{ q.w, -q.x, -q.y, -q.z };
			Quat t = qMul(q, v);
			Quat r = qMul(t, qi);
			x = r.x;
			y = r.y;
			z = r.z;
		}
		Quat view_q = qIdentity();

		bool  dragging = false;
		bool  scrubbing = false;
		bool  selecting = false; // shift+drag on timeline
		bool  rmb_panning = false;
		POINT last_mouse{ 0, 0 };
		int	  drag_pane = 0; // 1 left, 2 right
		// Selection state (frame indices, inclusive). (size_t)-1 => none
		size_t selection_anchor = (size_t)-1;
		size_t selection_start = (size_t)-1;
		size_t selection_end = (size_t)-1;

		// Per-key adjustable heights for 2D/3D panels (user resizable). Defaults applied lazily.
		std::map<std::string, int> panel2d_height; // pixels
		std::map<std::string, int> panel3d_height; // pixels
		std::map<std::string, int> timeline_numeric_height; // pixels for timeline numeric graphs
		std::map<std::string, int> timeline_categorical_height; // pixels for timeline categorical graphs
		// Pan offsets for 2D/3D spatial panels (in data space units)
		struct Vec3f_offset { float x, y, z; };
		std::map<std::string, Vec2f> panel2d_offset;
		std::map<std::string, Vec3f_offset> panel3d_offset;
		// Absolute centers for spatial panels in data space (decoupled from current point)
		std::map<std::string, Vec2f> panel2d_center;
		std::map<std::string, Vec3f_offset> panel3d_center;
		// Spatial panel dragging integrated into main drag system
		std::string spatial_drag_key;
		bool spatial_drag_is3d = false;
		int spatial_drag_panel_size = 0;
		int spatial_drag_margin = 0;
		bool resizing_panel = false;
		bool resizing_timeline = false; // true when resizing timeline graph
		std::string resizing_key;
		bool resizing_is3D = false;
		int resize_start_y = 0;
		int resize_orig_h = 0;
		bool resizing_pinned = false;
		// Base offset applied when decoding video frames (for range exports)
		size_t frame_index_offset = 0;
		// Infinite scroll/scrub support
		bool   lock_cursor = false;
		POINT  anchor_client{ 0, 0 };
		double scrub_accum = 0.0;
		bool   cursor_hidden = false;

		HWND	hwnd = nullptr;
		HCURSOR cursor_arrow = nullptr;
		HCURSOR cursor_hand = nullptr;
		HCURSOR cursor_grab = nullptr;
		HCURSOR cursor_sizens = nullptr;		bool	  playing = false;
		ULONG_PTR gdipToken = 0;
		bool	  diagnostics_visible = true; // toggled to show/hide overlay HRES diagnostics
		// Progress & full video preload state
		HWND		 progress_hwnd = nullptr;
		int			 progress_total = 0; // 0 => indeterminate animation
		int			 progress_current = 0;
		std::wstring progress_title;
		// Progress UI runs on its own thread so long-running loads/saves don't starve redraws
		std::thread			 progress_thread;
		std::atomic<bool>	 progress_thread_running{ false };
		HANDLE				 hProgressReady = nullptr;
		bool				 full_video_preload_enabled = true; // decode full video on load for hitch-less scrubbing
		std::vector<HBITMAP> preloaded_video_frames;			// fully decoded video frames
		int					 preloaded_video_w = 0, preloaded_video_h = 0;
		// Async decode worker (when not fully preloaded)
		std::thread			decode_worker;
		std::atomic<bool>	decode_worker_running{ false };
		std::atomic<size_t> requested_frame{ 0 };
		std::atomic<size_t> async_decoded_index{ (size_t)-1 };
		HBITMAP				async_decoded_bmp = nullptr;
		int					async_decoded_w = 0, async_decoded_h = 0;
		HANDLE				hDecodeEvent = nullptr;	   // manual-reset not needed; auto-reset is fine
		std::mutex			async_mutex;			   // protects async_decoded_bmp replacement
		bool				async_mode_enabled = true; // can toggle to fall back to old synchronous path

		// Video backing (Media Foundation)
		bool		 video_mode = true;		   // always record
		std::wstring video_path = L"temp.mp4"; // temporary recording file until SaveTelemetry
		int			 video_fps = 30;
		MfMp4Writer	 writer;
		MfMp4Reader	 reader;
		bool		 writer_inited = false;		// current active writer state
		bool		 writer_was_active = false; // ever successfully initialized during this capture session
		uint64_t	 frame_dur_hns = 0;
		HBITMAP		 decoded_cache_bmp = nullptr; // cache of last decoded frame
		size_t		 decoded_cache_idx = (size_t)-1;
		int			 decoded_w = 0, decoded_h = 0;
		// Diagnostics
		HRESULT writer_init_hr = E_FAIL; // HRESULT from writer.Init(); tracks failure cause
		HRESULT last_write_hr = S_OK;	 // HRESULT from most recent WriteFrame
		// Compression settings
		// Raised default quality: start in UltraQuality mode (higher bitrate + 4K cap + ultra sharp encoder tweaks).
		// Users can lower via SetVideoQualityPreset if file size becomes a concern.
		UINT32 video_bitrate = 2'000'000; // target ~10x+ reduction; combined with 720p cap for better efficiency
		BitmapCompression bmp_compression =
			BitmapCompression::PNG; // default bitmap compression (PNG for size; telemetry will usually exclude bitmaps)
		int	   jpeg_quality = 85;	// used if JPEG compression selected
		double capture_max_pixels = 1280.0 * 720.0; // default cap to 720p for ~4x pixel reduction vs 1080p
		bool   ultra_sharp_enabled = false; // disable advanced tweaks by default to further reduce decode overhead
		// Decode throttling to reduce scrub lag: skip expensive re-decodes if user moves quickly.
		DWORD last_decode_tick = 0;	   // GetTickCount-based timestamp of last successful decode
		int	  decode_throttle_ms = 15; // minimum interval between decodes when scrubbing rapidly

		// Progress window helpers -------------------------------------------------------
		static LRESULT CALLBACK ProgressWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
		{
			if (m == WM_PAINT)
			{
				PAINTSTRUCT ps;
				HDC			hdc = BeginPaint(h, &ps);
				RECT		rc;
				GetClientRect(h, &rc);
				HBRUSH bg = CreateSolidBrush(RGB(18, 18, 18));
				FillRect(hdc, &rc, bg);
				DeleteObject(bg);
				SetBkMode(hdc, TRANSPARENT);
				SetTextColor(hdc, RGB(235, 235, 235));
				LONG_PTR	 ptr = GetWindowLongPtrW(h, GWLP_USERDATA);
				auto		 self = reinterpret_cast<Viewer*>(ptr);
				std::wstring title = self ? self->progress_title : L"Working";
				TextOutW(hdc, 12, 10, title.c_str(), (int)title.size());
				int barX = 12, barY = rc.bottom - 32;
				int barW = rc.right - 24;
				int barH = 20;
				Rectangle(hdc, barX, barY, barX + barW, barY + barH);
				double frac = 0.0;
				int	   cur = 0, tot = 0;
				if (self)
				{
					cur = self->progress_current;
					tot = self->progress_total;
				}
				if (tot > 0)
					frac = std::min(1.0, std::max(0.0, (double)cur / (double)tot));
				else
					frac = (double)(cur % 100) / 100.0;
				int	   fillW = (int)(barW * frac);
				HBRUSH fillBr = CreateSolidBrush(RGB(70, 180, 85));
				RECT   fill{ barX + 1, barY + 1, barX + 1 + fillW, barY + barH - 1 };
				FillRect(hdc, &fill, fillBr);
				DeleteObject(fillBr);
				EndPaint(h, &ps);
				return 0;
			}
			return DefWindowProcW(h, m, w, l);
		}
		void BeginProgress(const std::wstring& title, int total)
		{
			progress_title = title;
			progress_total = total;
			progress_current = 0;
			if (progress_thread_running)
				return;
			progress_thread_running = true;
			if (!hProgressReady)
				hProgressReady = CreateEvent(NULL, TRUE, FALSE, NULL);
			progress_thread = std::thread([this]() {
				WNDCLASSW wc{};
				wc.lpfnWndProc = ProgressWndProc;
				wc.hInstance = GetModuleHandleW(nullptr);
				wc.lpszClassName = L"TelemetryProgress";
				wc.hCursor = LoadCursor(nullptr, IDC_WAIT);
				wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
				if (!GetClassInfoW(wc.hInstance, wc.lpszClassName, &wc))
					RegisterClassW(&wc);
				int	 W = 360, H = 90;
				int	 sx = GetSystemMetrics(SM_CXSCREEN);
				int	 sy = GetSystemMetrics(SM_CYSCREEN);
				HWND h = CreateWindowW(wc.lpszClassName, progress_title.c_str(), WS_POPUP | WS_BORDER | WS_VISIBLE,
					(sx - W) / 2, (sy - H) / 2, W, H, nullptr, nullptr, wc.hInstance, nullptr);
				progress_hwnd = h;
				SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)this);
				ShowWindow(h, SW_SHOW);
				UpdateWindow(h);
				SetEvent(hProgressReady); // signal window is ready
				// Periodic invalidation for smooth updates
				SetTimer(h, 1, 33, nullptr);
				MSG msg;
				while (progress_thread_running && GetMessageW(&msg, nullptr, 0, 0))
				{
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
				}
				if (IsWindow(h))
					DestroyWindow(h);
				progress_hwnd = nullptr;
				});
			// Wait until window is created so callers can safely update counters
			if (hProgressReady)
			{
				WaitForSingleObject(hProgressReady, 1000);
				ResetEvent(hProgressReady);
			}
		}
		void PumpProgress()
		{
			// Just poke the progress window; its own thread processes messages and WM_TIMER handles redraw
			if (progress_hwnd)
				InvalidateRect(progress_hwnd, nullptr, FALSE);
		}
		void EndProgress()
		{
			if (progress_thread_running)
			{
				progress_thread_running = false;
				if (progress_hwnd)
					PostMessageW(progress_hwnd, WM_CLOSE, 0, 0);
				if (progress_thread.joinable())
					progress_thread.join();
			}
		}

		// DPI awareness
		static void EnableDpiAwareness()
		{
			auto user32 = GetModuleHandleW(L"user32");
			if (user32)
			{
				using SetProcDpiAwCtx = BOOL(WINAPI*)(HANDLE);
#pragma warning(push)
#pragma warning(disable : 4191)
				auto setCtx =
					reinterpret_cast<SetProcDpiAwCtx>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
#pragma warning(pop)
				if (setCtx)
				{
					if (setCtx((HANDLE)-4))
						return;
				}
			}
			HMODULE shcore = LoadLibraryW(L"Shcore.dll");
#pragma warning(push)
#pragma warning(disable : 4191)
			if (shcore)
			{
				using SetAw = HRESULT(WINAPI*)(PROCESS_DPI_AWARENESS);
				auto p = reinterpret_cast<SetAw>(GetProcAddress(shcore, "SetProcessDpiAwareness"));
#pragma warning(pop)
				if (p)
					p(PROCESS_PER_MONITOR_DPI_AWARE);
				FreeLibrary(shcore);
			}
			else
			{
				SetProcessDPIAware();
			}
		}

		// Capture helpers
		void CaptureScreen(Frame& f)
		{
			// Ensure DPI awareness before querying monitor sizes to avoid scaled/cropped captures
			EnableDpiAwareness();
			// Capture the FULL PRIMARY monitor (not the virtual desktop) to avoid crops
			HDC			   hdc = GetDC(nullptr);
			HMONITOR	   hPrimary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
			MONITORINFOEXW mi{};
			mi.cbSize = sizeof(mi);
			RECT r{};
			if (hPrimary && GetMonitorInfoW(hPrimary, &mi))
				r = mi.rcMonitor;
			else
			{
				r.left = 0;
				r.top = 0;
				r.right = GetSystemMetrics(SM_CXSCREEN);
				r.bottom = GetSystemMetrics(SM_CYSCREEN);
			}
			int		   w = std::max<int>(1, (int)(r.right - r.left));
			int		   h = std::max<int>(1, (int)(r.bottom - r.top));
			HDC		   memdc = CreateCompatibleDC(hdc);
			BITMAPINFO bmi{};
			bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bmi.bmiHeader.biWidth = w;
			bmi.bmiHeader.biHeight = h;
			bmi.bmiHeader.biPlanes = 1;
			bmi.bmiHeader.biBitCount = 32;
			bmi.bmiHeader.biCompression = BI_RGB;
			void* bits = nullptr;
			HBITMAP dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
			f.bmp = dib;
			SelectObject(memdc, dib);
			BitBlt(memdc, 0, 0, w, h, hdc, r.left, r.top, SRCCOPY | CAPTUREBLT);
			// Memory optimization: downscale large captures to cap total pixels (configurable).
			double total = (double)w * (double)h;
			if (total > capture_max_pixels)
			{
				double	   scale = std::sqrt(capture_max_pixels / total);
				int		   nw = std::max(1, (int)std::round(w * scale));
				int		   nh = std::max(1, (int)std::round(h * scale));
				HDC		   downDC = CreateCompatibleDC(hdc);
				BITMAPINFO dbmi{};
				dbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				dbmi.bmiHeader.biWidth = nw;
				dbmi.bmiHeader.biHeight = nh;
				dbmi.bmiHeader.biPlanes = 1;
				dbmi.bmiHeader.biBitCount = 32;
				dbmi.bmiHeader.biCompression = BI_RGB;
				void* dbits = nullptr;
				HBITMAP downBmp = CreateDIBSection(hdc, &dbmi, DIB_RGB_COLORS, &dbits, nullptr, 0);
				HGDIOBJ oldDown = SelectObject(downDC, downBmp);
				SetStretchBltMode(downDC, HALFTONE);
				StretchBlt(downDC, 0, 0, nw, nh, memdc, 0, 0, w, h, SRCCOPY);
				SelectObject(downDC, oldDown);
				DeleteDC(downDC);
				// Replace original bitmap with downscaled version
				DeleteObject(f.bmp);
				f.bmp = downBmp;
				w = nw;
				h = nh;
			}
			DeleteDC(memdc);
			ReleaseDC(nullptr, hdc);
			f.width = w;
			f.height = h;
		}

		void HandleVideoWriteAndMaybeDiscard(Frame& f)
		{
			// Lazily init writer on first frame when we know dimensions (always recording)
			if (!writer_inited)
			{
				writer_init_hr =
					writer.Init(video_path, f.width, f.height, video_fps, video_bitrate, ultra_sharp_enabled);
				if (SUCCEEDED(writer_init_hr))
				{
					writer_inited = true;
					writer_was_active = true;
					frame_dur_hns = writer.FrameDurationHns();
				}
				else
				{
					writer_inited = false; // initialization failed; fallback reencode path will be used
				}
			}
			if (writer_inited && f.bmp)
			{
				std::vector<uint8_t> pixels;
				int					 stride = 0;
				if (ExtractBGRA(f.bmp, f.width, f.height, pixels, stride))
				{
					uint64_t idx = (uint64_t)frames.size();
					last_write_hr = writer.WriteFrame(pixels.data(), stride, f.width, f.height, idx);
					// IMPORTANT: Do NOT discard the bitmap here. We retain it until after a successful SaveTelemetry()
					// so that fallback ReencodeVideo() has image data if writer or file output fails.
				}
			}
		}

		bool ExtractBGRA(HBITMAP hbmp, int w, int h, std::vector<uint8_t>& out, int& stride)
		{
			if (!hbmp || w <= 0 || h <= 0)
				return false;
			BITMAPINFO bi{};
			bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bi.bmiHeader.biWidth = w;
			bi.bmiHeader.biHeight = -h; // top-down
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;
			bi.bmiHeader.biCompression = BI_RGB;
			out.resize((size_t)w * (size_t)h * 4);
			HDC hdc = GetDC(nullptr);
			int res = GetDIBits(hdc, hbmp, 0, (UINT)h, out.data(), &bi, DIB_RGB_COLORS);
			ReleaseDC(nullptr, hdc);
			stride = w * 4;
			return res != 0;
		}

		bool IsBitmapMostlyBlack(HBITMAP hbmp, int w, int h)
		{
			std::vector<uint8_t> px;
			int					 stride = 0;
			if (!ExtractBGRA(hbmp, w, h, px, stride))
				return false;
			size_t total = (size_t)w * h;
			size_t sample = std::min<size_t>(total, 5000);
			size_t step = total / sample;
			if (step == 0)
				step = 1;
			size_t dark = 0;
			for (size_t i = 0, s = 0; i < total && s < sample; i += step, ++s)
			{
				const uint8_t* p = &px[i * 4];
				if (p[0] < 4 && p[1] < 4 && p[2] < 4)
					++dark;
			}
			double frac = sample ? (double)dark / (double)sample : 0.0;
			return frac > 0.95;
		}

		// Helper: locate encoder CLSID for given mime type
		static bool GetEncoderClsid(const wchar_t* mime, CLSID& clsid)
		{
			UINT num = 0, size = 0;
			Gdiplus::GetImageEncodersSize(&num, &size);
			if (size == 0)
				return false;
			std::vector<BYTE> buf(size);
			auto			  enc = (Gdiplus::ImageCodecInfo*)buf.data();
			if (Gdiplus::GetImageEncoders(num, size, enc) != Gdiplus::Ok)
				return false;
			for (UINT i = 0; i < num; ++i)
			{
				if (wcscmp(enc[i].MimeType, mime) == 0)
				{
					clsid = enc[i].Clsid;
					return true;
				}
			}
			return false;
		}

		// Encode raw BGRA into PNG or JPEG; out receives compressed bytes. Returns true on success.
		static bool EncodeBitmap(const std::vector<uint8_t>& bgra, int w, int h, int stride, BitmapCompression mode,
			int jpegQuality, std::vector<uint8_t>& out)
		{
			if (w <= 0 || h <= 0)
				return false;
			if (mode == BitmapCompression::RawBGRA)
			{
				out = bgra;
				return true;
			}
			Gdiplus::Bitmap bmp(w, h, stride, PixelFormat32bppARGB, const_cast<BYTE*>(bgra.data()));
			CLSID			clsid{};
			const wchar_t* mime = (mode == BitmapCompression::PNG) ? L"image/png" : L"image/jpeg";
			if (!GetEncoderClsid(mime, clsid))
				return false;
			IStream* stream = nullptr;
			if (CreateStreamOnHGlobal(nullptr, TRUE, &stream) != S_OK)
				return false;
			Gdiplus::Status st = Gdiplus::Ok;
			if (mode == BitmapCompression::JPEG)
			{
				Gdiplus::EncoderParameters params;
				params.Count = 1;
				params.Parameter[0].Guid = Gdiplus::EncoderQuality;
				params.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
				params.Parameter[0].NumberOfValues = 1;
				ULONG q = (ULONG)jpegQuality;
				params.Parameter[0].Value = &q;
				st = bmp.Save(stream, &clsid, &params);
			}
			else
			{
				st = bmp.Save(stream, &clsid, nullptr);
			}
			if (st != Gdiplus::Ok)
			{
				stream->Release();
				return false;
			}
			// Extract bytes from IStream
			STATSTG stats{};
			if (stream->Stat(&stats, STATFLAG_NONAME) != S_OK)
			{
				stream->Release();
				return false;
			}
			LARGE_INTEGER  li{};
			ULARGE_INTEGER zero{};
			stream->Seek(li, STREAM_SEEK_SET, &zero);
			out.resize((size_t)stats.cbSize.QuadPart);
			ULONG read = 0;
			if (!out.empty())
			{
				stream->Read(out.data(), (ULONG)out.size(), &read);
			}
			stream->Release();
			return read == out.size();
		}

		// Decode PNG/JPEG bytes into HBITMAP (top-down BGRA)
		static HBITMAP DecodeBitmap(const std::vector<uint8_t>& bytes, int wExpected, int hExpected)
		{
			if (bytes.empty())
				return nullptr;
			IStream* stream = nullptr;
			HGLOBAL	 hMem = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
			if (!hMem)
				return nullptr;
			void* ptr = GlobalLock(hMem);
			memcpy(ptr, bytes.data(), bytes.size());
			GlobalUnlock(hMem);
			if (CreateStreamOnHGlobal(hMem, TRUE, &stream) != S_OK)
			{
				GlobalFree(hMem);
				return nullptr;
			}
			Gdiplus::Bitmap* bmp = Gdiplus::Bitmap::FromStream(stream);
			stream->Release();
			if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok)
			{
				delete bmp;
				return nullptr;
			}
			// Convert to HBITMAP
			HBITMAP		   hbmp = nullptr;
			Gdiplus::Color bg(0, 0, 0, 0);
			if (bmp->GetHBITMAP(bg, &hbmp) != Gdiplus::Ok)
			{
				delete bmp;
				return nullptr;
			}
			// (Optional) Could validate dimensions vs expected
			delete bmp;
			return hbmp;
		}

		void FinalizeVideo()
		{
			if (writer_inited)
			{
				writer.Finalize();
				writer_inited = false;
			}
			reader.Open(video_path);
		}

		void StartAsyncWorker()
		{
			if (decode_worker_running || !async_mode_enabled)
				return;
			if (!hDecodeEvent)
				hDecodeEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
			decode_worker_running = true;
			decode_worker = std::thread([this]() {
				while (decode_worker_running)
				{
					DWORD dw = WaitForSingleObject(hDecodeEvent, INFINITE);
					if (!decode_worker_running)
						break;
					if (!video_mode || full_video_preload_enabled)
						continue; // nothing to do
					size_t target = requested_frame.load();
					// Decode target frame sequentially (simple approach). Could add smart seek later.
					HBITMAP hbmp = nullptr;
					int		w = 0, h = 0;
					HRESULT hrSeq = reader.DecodeFrameSequential((uint64_t)(target + frame_index_offset), hbmp, w, h);
					if (SUCCEEDED(hrSeq) && hbmp)
					{
						std::lock_guard<std::mutex> lk(async_mutex);
						if (async_decoded_bmp && async_decoded_bmp != hbmp)
							DeleteObject(async_decoded_bmp);
						async_decoded_bmp = hbmp;
						async_decoded_w = w;
						async_decoded_h = h;
						async_decoded_index = target;
						if (hwnd)
							InvalidateRect(hwnd, nullptr, FALSE);
					}
					else if (hbmp)
					{
						DeleteObject(hbmp);
					}
				}
				});
		}

		void StopAsyncWorker()
		{
			if (!decode_worker_running)
				return;
			decode_worker_running = false;
			if (hDecodeEvent)
				SetEvent(hDecodeEvent);
			if (decode_worker.joinable())
				decode_worker.join();
			if (async_decoded_bmp)
			{
				DeleteObject(async_decoded_bmp);
				async_decoded_bmp = nullptr;
			}
			async_decoded_index = (size_t)-1;
		}

		// Fallback MP4 encoding from retained bitmaps (lossy path if writer was never active).
		void ReencodeVideo(const std::wstring& outPath)
		{
			// Find first frame with a bitmap to get dimensions
			int rw = 0, rh = 0;
			for (const auto& fr : frames)
			{
				if (fr.bmp)
				{
					rw = fr.width;
					rh = fr.height;
					break;
				}
			}
			if (rw <= 0 || rh <= 0)
				return; // no images to encode
			MfMp4Writer fallback;
			if (FAILED(fallback.Init(outPath, rw, rh, video_fps, video_bitrate, ultra_sharp_enabled)))
				return;
			uint64_t localIdx = 0;
			for (const auto& fr : frames)
			{
				if (!fr.bmp)
					continue; // already discarded from earlier attempts
				std::vector<uint8_t> px;
				int					 stride = 0;
				if (!ExtractBGRA(fr.bmp, fr.width, fr.height, px, stride))
					continue;
				fallback.WriteFrame(px.data(), stride, fr.width, fr.height, localIdx++);
			}
			fallback.Finalize();
		}

		// Window plumbing
		static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
		{
			if (msg == WM_CREATE)
			{
				CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
				SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
				return 0;
			}
			Viewer* self = reinterpret_cast<Viewer*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
			if (!self)
				return DefWindowProcW(hWnd, msg, wParam, lParam);
			switch (msg)
			{
			case WM_ERASEBKGND:
				return 1;
			case WM_COMMAND:
			{
				switch (LOWORD(wParam))
				{
				case ID_FILE_SAVE:
				{
					std::wstring path;
					if (self->PromptSaveFile(path))
					{
						bool ok = self->SaveTelemetry(path, false); // variable data only (no bitmaps)
						MessageBoxW(hWnd, ok ? L"Telemetry saved successfully." : L"Failed to save telemetry.",
							L"Save", ok ? MB_OK | MB_ICONINFORMATION : MB_OK | MB_ICONERROR);
					}
					break;
				}
				case ID_FILE_LOAD:
				{
					std::wstring path;
					if (self->PromptOpenFile(path))
					{
						bool ok = self->LoadTelemetry(path);
						if (ok)
						{
							self->BuildDatasets();
							self->current = 0;
							// Apply reset after loading
							self->timeline_numeric_height.clear();
							self->timeline_categorical_height.clear();
							self->panel2d_height.clear();
							self->panel3d_height.clear();
							self->panel2d_offset.clear();
							self->panel3d_offset.clear();
							self->panel2d_center.clear();
							self->panel3d_center.clear();
							self->spatial_zoom = 1.0;
							self->rot_yaw = 0.0; self->rot_pitch = 0.0; self->view_q = qIdentity();
							self->image_fit_done = false;
							self->ClampTimeline(hWnd);
							InvalidateRect(hWnd, nullptr, FALSE);
						}
						MessageBoxW(hWnd, ok ? L"Telemetry loaded." : L"Failed to load telemetry.", L"Load",
							ok ? MB_OK | MB_ICONINFORMATION : MB_OK | MB_ICONERROR);
					}
					break;
				}
				case ID_FILE_EXPORT_RANGE:
				{
					if (!self->HasSelection())
					{
						MessageBoxW(hWnd,
							L"No range selected. Hold Shift and drag on the timeline to select a range.",
							L"Export Range", MB_OK | MB_ICONINFORMATION);
						break;
					}
					size_t s = 0, e = 0;
					self->GetSelectionRange(s, e);
					if (s > e || e >= self->frames.size())
					{
						MessageBoxW(hWnd, L"Invalid selection range.", L"Export Range", MB_OK | MB_ICONERROR);
						break;
					}
					std::wstring path;
					if (self->PromptSaveRangeFile(path))
					{
						bool ok = self->SaveTelemetryRange(path, s, e, false);
						MessageBoxW(hWnd,
							ok ? L"Range exported successfully." : L"Failed to export selected range.",
							L"Export Range", ok ? MB_OK | MB_ICONINFORMATION : MB_OK | MB_ICONERROR);
					}
					break;
				}
				case ID_FILE_EXIT:
				{
					PostMessageW(hWnd, WM_CLOSE, 0, 0);
					break;
				}
				}
				break;
			}
			case WM_SETCURSOR:
			{
				if (LOWORD(lParam) == HTCLIENT)
				{
					if (self->dragging || self->rmb_panning)
					{
						SetCursor(self->cursor_grab);
						return TRUE;
					}
					if (self->resizing_panel || self->resizing_timeline)
					{
						SetCursor(self->cursor_sizens);
						return TRUE;
					}
					RECT rc{};
					GetClientRect(hWnd, &rc);
					int	  left_w = rc.right / 2;
					POINT pt;
					GetCursorPos(&pt);
					ScreenToClient(hWnd, &pt);
					// Check if hovering over any resize handle
					for (auto& rh : self->resize_hits)
					{
						if (pt.x >= rh.rc.left && pt.x < rh.rc.right && pt.y >= rh.rc.top && pt.y < rh.rc.bottom)
						{
							SetCursor(self->cursor_sizens);
							return TRUE;
						}
					}
					SetCursor(pt.x >= left_w ? self->cursor_hand : self->cursor_arrow);
					return TRUE;
				}
				break;
			}
			case WM_LBUTTONDOWN:
			{
				if (self->frames.empty())
					break;
				RECT rc{};
				GetClientRect(hWnd, &rc);
				int	 left_w = rc.right / 2;
				int	 x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
				bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
				bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
				// First priority: check resize hits (even over other interactions)
				if (x >= left_w)
				{
					for (auto& rh : self->resize_hits)
					{
						if (x >= rh.rc.left && x < rh.rc.right && y >= rh.rc.top && y < rh.rc.bottom)
						{
							if (rh.isTimelineNumeric || rh.isTimelineCategorical)
							{
								self->resizing_timeline = true;
								self->resizing_key = rh.key;
								self->resizing_is3D = rh.isTimelineCategorical;
								self->resize_start_y = y;
								if (rh.isTimelineNumeric)
									self->resize_orig_h = self->timeline_numeric_height.count(rh.key) ? self->timeline_numeric_height[rh.key] : 150;
								else
									self->resize_orig_h = self->timeline_categorical_height.count(rh.key) ? self->timeline_categorical_height[rh.key] : 150;
							}
							else
							{
								self->resizing_panel = true;
								self->resizing_key = rh.key;
								self->resizing_is3D = rh.is3D;
								self->resizing_pinned = rh.pinned;
								self->resize_orig_h = rh.is3D ? self->panel3d_height[rh.key] : self->panel2d_height[rh.key];
							}
							SetCapture(hWnd);
							return 0;
						}
					}
				}
				// Second: check pin icons
				for (auto& ph : self->pin_hits)
				{
					if (x >= ph.rc.left && x < ph.rc.right && y >= ph.rc.top && y < ph.rc.bottom)
					{
						if (self->pinned_keys.count(ph.key) != 0)
							self->pinned_keys.erase(ph.key);
						else
							self->pinned_keys.insert(ph.key);
						InvalidateRect(hWnd, nullptr, FALSE);
						return 0;
					}
				}
				// Third: check spatial panel hit (for panning)
				if (!shift && !alt && x >= left_w)
				{
					for (auto& sh : self->spatial_hits)
					{
						if (x >= sh.rc.left && x < sh.rc.right && y >= sh.rc.top && y < sh.rc.bottom)
						{
							// Use drag_pane == 3 for spatial panel dragging
							self->dragging = true;
							self->drag_pane = 3;
							self->spatial_drag_key = sh.key;
							self->spatial_drag_is3d = sh.is3D;
							self->spatial_drag_panel_size = sh.panelSize;
							self->spatial_drag_margin = sh.margin;
							// Ensure centers are initialized so the first drag doesn't pop
							if (!self->spatial_drag_is3d)
							{
								if (self->panel2d_center.find(sh.key) == self->panel2d_center.end())
								{
									const auto& vec = self->point2d_data[sh.key];
									if (!vec.empty())
										self->panel2d_center[sh.key] = Vec2f{ vec[std::min(self->current, vec.size() - 1)].x,
											vec[std::min(self->current, vec.size() - 1)].y };
									else
										self->panel2d_center[sh.key] = Vec2f{ 0.f, 0.f };
								}
							}
							else
							{
								if (self->panel3d_center.find(sh.key) == self->panel3d_center.end())
								{
									const auto& vec = self->point3d_data[sh.key];
									if (!vec.empty())
										self->panel3d_center[sh.key] = Vec3f_offset{ vec[std::min(self->current, vec.size() - 1)].x,
											vec[std::min(self->current, vec.size() - 1)].y,
											vec[std::min(self->current, vec.size() - 1)].z };
									else
										self->panel3d_center[sh.key] = Vec3f_offset{ 0.f, 0.f, 0.f };
								}
							}
							self->last_mouse = { x, y };
							SetCapture(hWnd);
							return 0;
						}
					}
				}
				if (alt && x >= left_w)
				{
					// Hit test label rectangles for pin toggle
					for (auto& lh : self->label_hits)
					{
						if (x >= lh.rc.left && x < lh.rc.right && y >= lh.rc.top && y < lh.rc.bottom)
						{
							if (self->pinned_keys.count(lh.key) != 0)
								self->pinned_keys.erase(lh.key);
							else
								self->pinned_keys.insert(lh.key);
							InvalidateRect(hWnd, nullptr, FALSE);
							return 0;
						}
					}
				}
				// If clicking on any label (variable name), do not scrub
				if (x >= left_w)
				{
					for (auto& lh : self->label_hits)
					{
						if (x >= lh.rc.left && x < lh.rc.right && y >= lh.rc.top && y < lh.rc.bottom)
						{
							return 0;
						}
					}
				}
				if (x < left_w)
				{
					self->drag_pane = 1;
					self->dragging = true;
					self->last_mouse = { x, y };
					SetCapture(hWnd);
				}
				else
				{ // Right pane: begin scrubbing or selection (cursor must remain visible)
					self->drag_pane = 2;
					self->last_mouse = { x, y };
					if (shift)
					{
						self->selecting = true;
						size_t idx = self->IndexFromTimelineX(x, rc.right);
						self->selection_anchor = idx;
						self->selection_start = idx;
						self->selection_end = idx;
						// Also scrub to the cursor position when starting selection
						self->current = idx;
					}
					else
					{
						// Clear selection on normal left-click
						self->selection_anchor = (size_t)-1;
						self->selection_start = (size_t)-1;
						self->selection_end = (size_t)-1;

						self->scrubbing = true;
						self->scrub_accum = 0.0;
						self->UpdateScrub(x, rc.right);
						if (self->cursor_hidden)
						{
							ShowCursor(TRUE);
							self->cursor_hidden = false;
						}
					}
				}
				InvalidateRect(hWnd, nullptr, FALSE);
				break;
			}
			case WM_LBUTTONUP:
			{
				if (self->dragging)
				{
					self->dragging = false;
					ReleaseCapture();
				}
				if (self->resizing_panel || self->resizing_timeline)
				{
					self->resizing_panel = false;
					self->resizing_timeline = false;
					ReleaseCapture();
					InvalidateRect(hWnd, nullptr, FALSE);
				}
				if (self->scrubbing)
				{
					self->scrubbing = false;
				}
				if (self->selecting)
				{
					self->selecting = false;
				}
				break;
			}
			case WM_MBUTTONDOWN:
			{
				self->mmb_rotating = true;
				self->last_mouse = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
				SetCapture(hWnd);
				break;
			}
			case WM_MBUTTONUP:
			{
				self->mmb_rotating = false;
				ReleaseCapture();
				break;
			}
			case WM_RBUTTONDOWN:
			{
				if (self->frames.empty())
					break;
				int	 x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
				RECT rc{};
				GetClientRect(hWnd, &rc);
				int left_w = rc.right / 2;
				self->rmb_panning = true;
				self->dragging = true;
				self->drag_pane = (x >= left_w) ? 2 : 1;
				self->last_mouse = { x, y };
				if (self->drag_pane == 2)
				{
					self->lock_cursor = true;
					self->anchor_client = { x, y };
					if (!self->cursor_hidden)
					{
						ShowCursor(FALSE);
						self->cursor_hidden = true;
					}
				}
				SetCapture(hWnd);
				break;
			}
			case WM_RBUTTONUP:
			{
				self->dragging = false;
				self->rmb_panning = false;
				if (self->lock_cursor)
				{
					self->lock_cursor = false;
					if (self->cursor_hidden)
					{
						ShowCursor(TRUE);
						self->cursor_hidden = false;
					}
				}
				ReleaseCapture();
				break;
			}
			case WM_MOUSEMOVE:
			{
				int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
				// Resizing spatial panel or timeline graph takes precedence over other mouse-move behaviors
				if (self->resizing_panel)
				{
					int dy = y - self->resize_start_y;
					int new_h = std::max(120, std::min(900, self->resize_orig_h + dy));
					if (self->resizing_is3D)
						self->panel3d_height[self->resizing_key] = new_h;
					else
						self->panel2d_height[self->resizing_key] = new_h;
					self->ClampTimeline(hWnd); // update scroll bounds with new heights
					self->last_mouse = { x, y };
					InvalidateRect(hWnd, nullptr, FALSE);
					break;
				}
				if (self->resizing_timeline)
				{
					int dy = y - self->resize_start_y;
					int new_h = std::max(80, std::min(600, self->resize_orig_h + dy));
					if (self->resizing_is3D) // using is3D flag to track categorical vs numeric
						self->timeline_categorical_height[self->resizing_key] = new_h;
					else
						self->timeline_numeric_height[self->resizing_key] = new_h;
					self->ClampTimeline(hWnd); // update scroll bounds with new heights
					self->last_mouse = { x, y };
					InvalidateRect(hWnd, nullptr, FALSE);
					break;
				}

				// Scrub path: lightweight updates + paint coalescing
				if (self->scrubbing)
				{
					RECT rc{};
					GetClientRect(hWnd, &rc);
					self->UpdateScrub(x, rc.right);
					self->last_mouse = { x, y };
					static DWORD lastPaintTick = 0;
					DWORD		 nowTick = GetTickCount();
					if (nowTick - lastPaintTick > 15)
					{
						InvalidateRect(hWnd, nullptr, FALSE);
						lastPaintTick = nowTick;
					}
					break; // skip further processing while actively scrubbing
				}
				// Selection path: shift+drag updating selection range
				if (self->selecting)
				{
					RECT rc{};
					GetClientRect(hWnd, &rc);
					size_t idx = self->IndexFromTimelineX(x, rc.right);
					if (self->selection_anchor != (size_t)-1)
					{
						if (idx >= self->selection_anchor)
						{
							self->selection_start = self->selection_anchor;
							self->selection_end = idx;
						}
						else
						{
							self->selection_start = idx;
							self->selection_end = self->selection_anchor;
						}
					}
					// Also scrub to the cursor position during selection
					self->current = idx;
					self->last_mouse = { x, y };
					static DWORD lastPaintTickSel = 0;
					DWORD		 nowSel = GetTickCount();
					if (nowSel - lastPaintTickSel > 15)
					{
						InvalidateRect(hWnd, nullptr, FALSE);
						lastPaintTickSel = nowSel;
					}
					break; // selection in progress
				}
				// Regular dragging (image, timeline, or spatial panel)
				if (self->dragging)
				{
					int dx = x - self->last_mouse.x, dy = y - self->last_mouse.y;
					if (self->drag_pane == 1)
					{
						self->img_pos_x += dx;
						self->img_pos_y += dy;
						self->last_mouse = { x, y };
					}
					else if (self->drag_pane == 2)
					{
						self->scroll_h -= (double)dx;
						self->scroll_pos -= dy;
						if (self->scroll_pos < 0)
							self->scroll_pos = 0;
						self->ClampTimeline(hWnd);
						if (self->lock_cursor)
						{
							POINT scr = self->anchor_client;
							ClientToScreen(hWnd, &scr);
							SetCursorPos(scr.x, scr.y);
							self->last_mouse = self->anchor_client;
						}
						else
						{
							self->last_mouse = { x, y };
						}
					}
					else if (self->drag_pane == 3)
					{
						// Spatial panel panning (2D/3D graphs) with anchored center in data space
						int drawableSize = std::max(1, self->spatial_drag_panel_size - 2 * self->spatial_drag_margin);
						if (self->spatial_drag_is3d)
						{
							auto& center = self->panel3d_center[self->spatial_drag_key];
							auto  rfIt = self->range3d.find(self->spatial_drag_key);
							if (rfIt != self->range3d.end())
							{
								const auto& rf = rfIt->second;
								float wx = (rf.maxx - rf.minx) / (float)std::max(1.0, self->spatial_zoom);
								float wy = (rf.maxy - rf.miny) / (float)std::max(1.0, self->spatial_zoom);
								center.x -= (float)dx * wx / (float)drawableSize;
								center.y += (float)dy * wy / (float)drawableSize; // invert Y
								// clamp center so window stays within bounds
								float hx = wx * 0.5f, hy = wy * 0.5f;
								center.x = std::max(rf.minx + hx, std::min(rf.maxx - hx, center.x));
								center.y = std::max(rf.miny + hy, std::min(rf.maxy - hy, center.y));
							}
						}
						else
						{
							auto& center = self->panel2d_center[self->spatial_drag_key];
							auto  rfIt = self->range2d.find(self->spatial_drag_key);
							if (rfIt != self->range2d.end())
							{
								const auto& rf = rfIt->second;
								float wx = (rf.maxx - rf.minx) / (float)std::max(1.0, self->spatial_zoom);
								float wy = (rf.maxy - rf.miny) / (float)std::max(1.0, self->spatial_zoom);
								center.x -= (float)dx * wx / (float)drawableSize;
								center.y += (float)dy * wy / (float)drawableSize; // invert Y
								float hx = wx * 0.5f, hy = wy * 0.5f;
								center.x = std::max(rf.minx + hx, std::min(rf.maxx - hx, center.x));
								center.y = std::max(rf.miny + hy, std::min(rf.maxy - hy, center.y));
							}
						}
						self->last_mouse = { x, y };
					}
					InvalidateRect(hWnd, nullptr, FALSE);
				}
				else if (self->mmb_rotating)
				{
					int dx = x - self->last_mouse.x, dy = y - self->last_mouse.y;
					// Revised mapping: mouse UP (negative dy) -> positive pitch (global X), mouse RIGHT (positive
					// dx) -> positive yaw (global Z)
					self->rot_pitch += (-dy) * 0.01; // pitch about X (unbounded)
					// Invert yaw direction per request (mouse RIGHT should now rotate view left)
					self->rot_yaw += (-dx) * 0.01; // yaw about Z (unbounded, inverted sign)
					// Wrap angles to keep numeric stability for very long sessions
					auto wrap = [&](double a) {
						const double twoPi = 6.283185307179586;
						if (a > twoPi || a < -twoPi)
							a = std::fmod(a, twoPi);
						return a;
						};
					self->rot_pitch = wrap(self->rot_pitch);
					self->rot_yaw = wrap(self->rot_yaw);
					Quat qYaw = qFromAxisAngle(0.0, 0.0, 1.0, self->rot_yaw);
					Quat qPitch = qFromAxisAngle(1.0, 0.0, 0.0, self->rot_pitch);
					// Compose yaw then pitch
					self->view_q = qMul(qPitch, qYaw);
					qNormalize(self->view_q);
					self->last_mouse = { x, y };
					InvalidateRect(hWnd, nullptr, FALSE);
				}
				// Passive mouse move: just show cursor if previously hidden
				// Only restore cursor when not in lock/pan/rotate modes
				if (self->cursor_hidden && !self->lock_cursor && !self->rmb_panning && !self->mmb_rotating)
				{
					ShowCursor(TRUE);
					self->cursor_hidden = false;
				}
				InvalidateRect(hWnd, nullptr, FALSE);
				break;
			}
			case WM_MOUSEWHEEL:
			{
				if (self->frames.empty())
					break;
				int	  delta = GET_WHEEL_DELTA_WPARAM(wParam);
				POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
				ScreenToClient(hWnd, &pt);
				RECT rc{};
				GetClientRect(hWnd, &rc);
				int	 left_w = rc.right / 2;
				bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
				// IMPORTANT: Do not touch how this works â€” scroll zooms, Ctrl+scroll scrubs
				if (ctrl)
				{
					int steps = delta / WHEEL_DELTA;
					if (steps)
					{
						ptrdiff_t n = (ptrdiff_t)self->frames.size();
						ptrdiff_t cur = (ptrdiff_t)self->current;
						cur -= steps;
						if (cur < 0)
							cur = 0;
						if (cur > n - 1)
							cur = n - 1;
						self->current = (size_t)cur;
					}
				}
				else if (pt.x < left_w)
				{
					double factor = (delta > 0) ? 1.2 : (1.0 / 1.2);
					double old = self->image_zoom;
					self->image_zoom *= factor;
					if (self->image_zoom < 0.1)
						self->image_zoom = 0.1;
					self->img_pos_x = pt.x - (pt.x - self->img_pos_x) * (self->image_zoom / old);
					self->img_pos_y = pt.y - (pt.y - self->img_pos_y) * (self->image_zoom / old);
				}
				else
				{
					// Also zoom spatial 2D/3D panels around the current point
					double factor = (delta > 0) ? 1.2 : (1.0 / 1.2);
					self->spatial_zoom *= factor;
					if (self->spatial_zoom < 1.0)
						self->spatial_zoom = 1.0;
					if (self->spatial_zoom > 100.0)
						self->spatial_zoom = 100.0;
					self->ZoomTimelineAt(pt.x, rc, delta);
				}
				InvalidateRect(hWnd, nullptr, FALSE);
				break;
			}
			case WM_KEYDOWN:
			{
				if (wParam == VK_SPACE)
				{
					self->playing = !self->playing;
					KillTimer(hWnd, 1);
					if (self->playing)
					{
						int d = self->frames[self->current].delay_ms;
						if (d <= 0)
							d = 33;
						SetTimer(hWnd, 1, (UINT)d, nullptr);
					}
				}
				else if (wParam == 'D' || wParam == 'd')
				{
					self->diagnostics_visible = !self->diagnostics_visible;
					InvalidateRect(hWnd, nullptr, FALSE);
				}
				else if (wParam == 'R' || wParam == 'r')
				{
					// Reset all timeline graph and panel sizes to default
					self->timeline_numeric_height.clear();
					self->timeline_categorical_height.clear();
					self->panel2d_height.clear();
					self->panel3d_height.clear();
					self->panel2d_offset.clear();
					self->panel3d_offset.clear();
					self->panel2d_center.clear();
					self->panel3d_center.clear();
					self->spatial_zoom = 1.0;
					self->rot_yaw = 0.0; self->rot_pitch = 0.0; self->view_q = qIdentity();
					self->ClampTimeline(hWnd);
					// Fit the left video/image to current viewport
					RECT rcFit{}; GetClientRect(hWnd, &rcFit);
					int fit_left_w = rcFit.right / 2; int fit_h = rcFit.bottom;
					if (!self->frames.empty())
					{
						auto& fFit = self->frames[self->current];
						if (fFit.width > 0 && fFit.height > 0)
						{
							double zx = (double)fit_left_w / (double)fFit.width;
							double zy = (double)fit_h / (double)fFit.height;
							self->image_zoom = std::max(0.01, std::min(zx, zy));
							double vw0 = fFit.width * self->image_zoom;
							double vh0 = fFit.height * self->image_zoom;
							self->img_pos_x = (fit_left_w - vw0) * 0.5;
							self->img_pos_y = (fit_h - vh0) * 0.5;
							self->image_fit_done = true; // mark fit applied
						}
					}
					InvalidateRect(hWnd, nullptr, FALSE);
				}
				else if (wParam == VK_LEFT && self->current > 0)
					--self->current;
				else if (wParam == VK_RIGHT && self->current + 1 < self->frames.size())
					++self->current;
				InvalidateRect(hWnd, nullptr, FALSE);
				break;
			}
			case WM_CHAR:
			{
				if (self->search_active)
				{
					wchar_t c = (wchar_t)wParam;
					if (c == 27)
					{
						self->search_active = false;
						self->search_filter.clear();
					}
					else if (c == L'\r')
					{
						self->search_active = false;
					}
					else if (c == L'\b')
					{
						if (!self->search_filter.empty())
							self->search_filter.pop_back();
					}
					else if (c >= 32 && c < 127)
					{
						self->search_filter.push_back((char)tolower((int)c));
					}
					InvalidateRect(hWnd, nullptr, FALSE);
				}
				else
				{
					if (wParam == 'F' || wParam == 'f')
					{
						self->search_active = true;
						// Always scroll timelines to top when initiating search
						self->scroll_pos = 0;
						self->ClampTimeline(hWnd);
						InvalidateRect(hWnd, nullptr, FALSE);
					}
				}
				break;
			}
			case WM_TIMER:
			{
				if (wParam == 1)
				{
					if (self->current + 1 < self->frames.size())
					{
						++self->current;
						int d = self->frames[self->current].delay_ms;
						if (d <= 0)
							d = 33;
						KillTimer(hWnd, 1);
						SetTimer(hWnd, 1, (UINT)d, nullptr);
						InvalidateRect(hWnd, nullptr, FALSE);
					}
					else
					{
						self->playing = false;
						KillTimer(hWnd, 1);
					}
				}
				break;
			}
			case WM_PAINT:
			{
				self->OnPaint(hWnd);
				break;
			}
			case WM_DESTROY:
			{
				if (self->playing)
					KillTimer(hWnd, 1);
				PostQuitMessage(0);
				break;
			}
			default:
				return DefWindowProcW(hWnd, msg, wParam, lParam);
			}
			return 0;
		}

		void RegisterWindowClass()
		{
			WNDCLASSW wc{};
			wc.lpfnWndProc = WndProc;
			wc.hInstance = GetModuleHandleW(nullptr);
			wc.lpszClassName = L"TelemetryWindow";
			wc.style = CS_HREDRAW | CS_VREDRAW;
			wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
			wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
			RegisterClassW(&wc);
			cursor_arrow = LoadCursorW(nullptr, IDC_ARROW);
			cursor_hand = LoadCursorW(nullptr, IDC_HAND);
			cursor_grab = LoadCursorW(nullptr, IDC_SIZEALL);
			cursor_sizens = LoadCursorW(nullptr, IDC_SIZENS);
		}		void ClampTimeline(HWND hWnd)
		{
			RECT rc{};
			GetClientRect(hWnd, &rc);
			int left_w = rc.right / 2;
			int pane_w = rc.right - left_w;
			int sb_w = GetSystemMetrics(SM_CXVSCROLL);
			int g_left = 10, g_right = pane_w - 10 - sb_w;
			int view_w = std::max(1, g_right - g_left);
			int eff_w = (int)(view_w * zoom_factor);
			int max_h = std::max(0, eff_w - view_w);
			if (scroll_h < 0.0)
				scroll_h = 0.0;
			if (scroll_h > (double)max_h)
				scroll_h = (double)max_h;
			// Content height should match OnPaint layout exactly
			const int gh = 150;			   // numeric/categorical graph height
			const int gh2 = gh * 2;		   // 2D/3D panel height
			const int top_margin = 20;	   // initial bottom_y
			const int spacing_numcat = 50; // we use graph_h + 50 for numeric/categorical
			const int spacing_2d3d = 40;   // we use ph + 40 for 2D/3D
			int		  content_h = top_margin;
			content_h += (int)plot_data.size() * (gh + spacing_numcat);
			content_h += (int)cat_data.size() * (gh + spacing_numcat);
			// Initialize defaults for spatial panels if absent
			int default_spatial_h = gh2;
			for (auto& kv : point2d_data)
				if (!panel2d_height.count(kv.first)) panel2d_height[kv.first] = default_spatial_h;
			for (auto& kv : point3d_data)
				if (!panel3d_height.count(kv.first)) panel3d_height[kv.first] = default_spatial_h;
			for (auto& kv : panel2d_height)
				content_h += kv.second + spacing_2d3d;
			for (auto& kv : panel3d_height)
				content_h += kv.second + spacing_2d3d;
			if (max_events_per_frame > 0)
				content_h += std::max(60, (int)(max_event_name_length * 8 + 30)) + 50;
			int visible_h = rc.bottom;
			int max_v = std::max(0, content_h - visible_h);
			if (scroll_pos < 0)
				scroll_pos = 0;
			if (scroll_pos > max_v)
				scroll_pos = max_v;
		}

		void ZoomTimelineAt(int mouse_x, const RECT& rc, int wheelDelta)
		{
			int	   left_w = rc.right / 2;
			int	   pane_w = rc.right - left_w;
			int	   sb_w = GetSystemMetrics(SM_CXVSCROLL);
			int	   g_left = 10, g_right = pane_w - 10 - sb_w;
			int	   view_w = std::max(1, g_right - g_left);
			double norm_x = (double)(mouse_x - (left_w + g_left)) / (double)view_w;
			if (norm_x < 0.0)
				norm_x = 0.0;
			if (norm_x > 1.0)
				norm_x = 1.0;
			double old_zoom = zoom_factor;
			double eff_old = (double)view_w * old_zoom;
			double start_frac_old = (eff_old > 0.0) ? (scroll_h / eff_old) : 0.0;
			double view_frac_old = (eff_old > 0.0) ? ((double)view_w / eff_old) : 1.0;
			double xfrac = start_frac_old + norm_x * view_frac_old;
			double factor = (wheelDelta > 0) ? 1.2 : (1.0 / 1.2);
			zoom_factor *= factor;
			if (zoom_factor < 1.0)
				zoom_factor = 1.0;
			double eff_new = (double)view_w * zoom_factor;
			double view_frac_new = (eff_new > 0.0) ? ((double)view_w / eff_new) : 1.0;
			double start_frac_new = xfrac - norm_x * view_frac_new;
			if (start_frac_new < 0.0)
				start_frac_new = 0.0;
			double max_start = std::max(0.0, 1.0 - view_frac_new);
			if (start_frac_new > max_start)
				start_frac_new = max_start;
			scroll_h = start_frac_new * eff_new;
		}

		void UpdateScrub(int x, int client_w)
		{
			if (frames.empty())
				return;
			int left_w = client_w / 2;
			int pane_w = client_w - left_w;
			int sb_w = GetSystemMetrics(SM_CXVSCROLL);
			int g_left = 10, g_right = pane_w - 10 - sb_w;
			int view_w = g_right - g_left;
			if (view_w <= 0)
				return;
			int local = x - left_w;
			int gx = local - g_left;
			if (gx < 0)
				gx = 0;
			if (gx > view_w)
				gx = view_w;
			double eff = (double)view_w * zoom_factor;
			double start_frac = (eff > 0.0) ? (scroll_h / eff) : 0.0;
			double view_frac = (eff > 0.0) ? ((double)view_w / eff) : 1.0;
			double nx = (double)gx / (double)view_w;
			double xf = nx * view_frac + start_frac;
			xf = std::max(0.0, std::min(1.0, xf));
			size_t n = frames.size();
			size_t idx = (size_t)(xf * (n - 1) + 0.5);
			if (idx >= n)
				idx = n - 1;
			current = idx;
		}

		size_t IndexFromTimelineX(int x, int client_w) const
		{
			if (frames.empty())
				return 0;
			int left_w = client_w / 2;
			int pane_w = client_w - left_w;
			int sb_w = GetSystemMetrics(SM_CXVSCROLL);
			int g_left = 10, g_right = pane_w - 10 - sb_w;
			int view_w = g_right - g_left;
			if (view_w <= 0)
				return 0;
			int local = x - left_w;
			int gx = local - g_left;
			if (gx < 0)
				gx = 0;
			if (gx > view_w)
				gx = view_w;
			double eff = (double)view_w * zoom_factor;
			double start_frac = (eff > 0.0) ? (scroll_h / eff) : 0.0;
			double view_frac = (eff > 0.0) ? ((double)view_w / eff) : 1.0;
			double nx = (double)gx / (double)view_w;
			double xf = nx * view_frac + start_frac;
			xf = std::max(0.0, std::min(1.0, xf));
			size_t n = frames.size();
			size_t idx = (size_t)(xf * (n - 1) + 0.5);
			if (idx >= n)
				idx = n - 1;
			return idx;
		}

		bool HasSelection() const
		{
			return selection_start != (size_t)-1 && selection_end != (size_t)-1 && selection_start <= selection_end;
		}
		void GetSelectionRange(size_t& outStart, size_t& outEnd) const
		{
			if (!HasSelection())
			{
				outStart = outEnd = 0;
				return;
			}
			outStart = selection_start;
			outEnd = selection_end;
		}

		static void project_iso(float nx, float ny, float nz, float& outx, float& outy)
		{
			float xp = (nx - nz) * 0.866f;
			float yp = (nx + nz) * 0.5f + (1.0f - ny);
			outx = (xp + 0.866f) / (2.0f * 0.866f);
			outy = 1.0f - std::max(0.0f, std::min(1.0f, yp * 0.5f));
		}

		static void eulerToBasis(const Vec3f& deg, Vec3f& X, Vec3f& Y, Vec3f& Z)
		{
			double rx = deg.x * M_PI / 180.0, ry = deg.y * M_PI / 180.0, rz = deg.z * M_PI / 180.0;
			double cx = cos(rx), sx = sin(rx), cy = cos(ry), sy = sin(ry), cz = cos(rz), sz = sin(rz);
			X = Vec3f{ (float)(cz * cy), (float)(sz * cy), (float)(-sy) };
			Y = Vec3f{ (float)(cz * sy * sx - sz * cx), (float)(sz * sy * sx + cz * cx), (float)(cy * sx) };
			Z = Vec3f{ (float)(cz * sy * cx + sz * sx), (float)(sz * sy * cx - cz * sx), (float)(cy * cx) };
		}

		void OnPaint(HWND hWnd)
		{
			PAINTSTRUCT ps;
			HDC			hdc_win = BeginPaint(hWnd, &ps);
			RECT		rc{};
			GetClientRect(hWnd, &rc);
			int		W = rc.right, H = rc.bottom;
			HDC		hdc = CreateCompatibleDC(hdc_win);
			HBITMAP hbm = CreateCompatibleBitmap(hdc_win, W, H);
			SelectObject(hdc, hbm);
			FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
			SetBkMode(hdc, TRANSPARENT);
			SetTextColor(hdc, RGB(255, 255, 255));
			if (frames.empty())
			{
				TextOutA(hdc, 10, 10, "No telemetry frames loaded.", 27);
				BitBlt(hdc_win, 0, 0, W, H, hdc, 0, 0, SRCCOPY);
				DeleteObject(hbm);
				DeleteDC(hdc);
				EndPaint(hWnd, &ps);
				return;
			}
			if (current >= frames.size())
				current = frames.size() - 1;
			const Frame& f = frames[current];
			int			 left_w = W / 2;
			int			 pane_w = W - left_w;
			int			 sb_w = GetSystemMetrics(SM_CXVSCROLL), sb_h = GetSystemMetrics(SM_CYHSCROLL);
			label_hits.clear();
			pin_hits.clear();
			resize_hits.clear();
			spatial_hits.clear();
			// Draw search bar (top right of timeline area) when active
			if (search_active)
			{
				std::string disp = "/" + search_filter + "_";
				RECT		rBar{ left_w + 10, 5, left_w + 200, 25 };
				HBRUSH		br = CreateSolidBrush(RGB(30, 30, 30));
				FillRect(hdc, &rBar, br);
				DeleteObject(br);
				TextOutA(hdc, rBar.left + 4, rBar.top + 4, disp.c_str(), (int)disp.size());
			}
			else if (!search_filter.empty())
			{
				std::string disp = "Filter: " + search_filter;
				TextOutA(hdc, left_w + 10, 5, disp.c_str(), (int)disp.size());
			}
			// Left image
			{
				HRGN clip = CreateRectRgn(0, 0, left_w, H);
				SelectClipRgn(hdc, clip);
				// One-time fit-to-panel so the full screen is visible initially
				if (!image_fit_done && f.width > 0 && f.height > 0)
				{
					int	   panel_w = std::max(1, left_w);
					int	   panel_h = std::max(1, H);
					double zx = (double)panel_w / (double)f.width;
					double zy = (double)panel_h / (double)f.height;
					image_zoom = std::max(0.01, std::min(zx, zy));
					double vw0 = f.width * image_zoom, vh0 = f.height * image_zoom;
					img_pos_x = (panel_w - vw0) * 0.5;
					img_pos_y = (panel_h - vh0) * 0.5;
					image_fit_done = true;
				}
				double vw = f.width * image_zoom, vh = f.height * image_zoom;
				SetStretchBltMode(hdc, HALFTONE);
				HBITMAP drawBmp = f.bmp;
				if (!drawBmp && video_mode)
				{
					// Fast path: full preload available
					if (!preloaded_video_frames.empty() && current < preloaded_video_frames.size())
					{
						HBITMAP pbmp = preloaded_video_frames[current];
						if (pbmp)
						{
							drawBmp = pbmp;
							decoded_w = preloaded_video_w;
							decoded_h = preloaded_video_h;
							decoded_cache_idx = current;
						}
					}
					if (!drawBmp && async_mode_enabled && !full_video_preload_enabled)
					{
						// Async mode: request decode if not already matching; use stale async frame as fallback.
						if (async_decoded_index != current)
						{
							requested_frame.store(current);
							if (hDecodeEvent)
								SetEvent(hDecodeEvent);
						}
						{
							std::lock_guard<std::mutex> lk(async_mutex);
							if (async_decoded_index == current && async_decoded_bmp)
							{
								drawBmp = async_decoded_bmp;
								decoded_w = async_decoded_w;
								decoded_h = async_decoded_h;
								decoded_cache_idx = current;
							}
							else if (async_decoded_bmp)
							{
								// Show last decoded frame (may be off by a few) for responsiveness.
								drawBmp = async_decoded_bmp;
								decoded_w = async_decoded_w;
								decoded_h = async_decoded_h;
							}
						}
					}
					else if (!drawBmp && !async_mode_enabled)
					{
						auto findCached = [&](size_t idx) -> DecodedFrameCacheEntry* {
							for (auto& e : frame_cache)
								if (e.index == idx)
									return &e;
							return nullptr;
							};
						if (auto* cached = findCached(current))
						{ // fast path cache hit
							drawBmp = cached->bmp;
							decoded_w = cached->w;
							decoded_h = cached->h;
						}
						DWORD nowTick = GetTickCount();
						bool  throttleActive =
							(last_decode_tick != 0) && ((nowTick - last_decode_tick) < (DWORD)decode_throttle_ms);
						bool largeBackwardJump = scrubbing && decoded_cache_bmp && decoded_cache_idx != (size_t)-1
							&& current + 8 < decoded_cache_idx;
						if (!drawBmp)
						{
							if (largeBackwardJump)
							{
								// Defer expensive rewind; show last decoded frame until user slows movement.
								drawBmp = decoded_cache_bmp; // may be null; fallback handled later
							}
							else if (decoded_cache_idx == current)
							{
								drawBmp = decoded_cache_bmp;
							}
							else if (throttleActive && decoded_cache_bmp)
							{
								drawBmp = decoded_cache_bmp;
								decoded_cache_idx = current; // treat reused frame as approximation
							}
							else
							{
								if (decoded_cache_bmp)
								{
									DeleteObject(decoded_cache_bmp);
									decoded_cache_bmp = nullptr;
								}
								if (frame_dur_hns == 0)
									frame_dur_hns = reader.EstimatedFrameDurationHns();
								HRESULT hrPrimary = reader.DecodeFrame((uint64_t)(current + frame_index_offset),
									frame_dur_hns, decoded_cache_bmp, decoded_w, decoded_h);
								last_decode_tick = nowTick;
								bool needFallback = (FAILED(hrPrimary) || !decoded_cache_bmp);
								if (!needFallback && decoded_cache_bmp
									&& IsBitmapMostlyBlack(decoded_cache_bmp, decoded_w, decoded_h))
								{
									needFallback = true;
									DeleteObject(decoded_cache_bmp);
									decoded_cache_bmp = nullptr;
									decoded_cache_idx = (size_t)-1;
									decoded_w = decoded_h = 0;
								}
								if (needFallback)
								{
									// Sequential fallback (may trigger reader rewind if earlier frame then
									// sequentialIndex)
									HBITMAP seqBmp = nullptr;
									int		sw = 0, sh = 0;
									HRESULT hrSeq = reader.DecodeFrameSequential(
										(uint64_t)(current + frame_index_offset), seqBmp, sw, sh);
									// Adjust for range offset if primary failed before this fallback
									bool seqOk = SUCCEEDED(hrSeq) && seqBmp;
									if (seqOk && seqBmp && IsBitmapMostlyBlack(seqBmp, sw, sh))
									{
										seqOk = false;
										DeleteObject(seqBmp);
										seqBmp = nullptr;
									}
									if (seqOk)
									{
										decoded_cache_bmp = seqBmp;
										decoded_w = sw;
										decoded_h = sh;
										decoded_cache_idx = current;
									}
									else if (seqBmp)
									{
										DeleteObject(seqBmp);
									}
								}
								else
								{
									decoded_cache_idx = current; // primary path succeeded
								}
								drawBmp = decoded_cache_bmp;
								// Populate cache with a clone if fresh decode succeeded and not cached
								if (drawBmp && !findCached(current))
								{
									HDC		hdcSys = GetDC(nullptr);
									HDC		srcDC = CreateCompatibleDC(hdcSys);
									HGDIOBJ oldSrc = SelectObject(srcDC, drawBmp);
									BITMAP	bm{};
									GetObject(drawBmp, sizeof(bm), &bm);
									int		   cw = bm.bmWidth, ch = bm.bmHeight;
									BITMAPINFO bi{};
									bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
									bi.bmiHeader.biWidth = cw;
									bi.bmiHeader.biHeight = ch;
									bi.bmiHeader.biPlanes = 1;
									bi.bmiHeader.biBitCount = 32;
									bi.bmiHeader.biCompression = BI_RGB;
									void* bits = nullptr;
									HBITMAP cloneBmp = CreateDIBSection(hdcSys, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
									if (cloneBmp && bits)
									{
										HDC		dstDC = CreateCompatibleDC(hdcSys);
										HGDIOBJ oldDst = SelectObject(dstDC, cloneBmp);
										BitBlt(dstDC, 0, 0, cw, ch, srcDC, 0, 0, SRCCOPY);
										SelectObject(dstDC, oldDst);
										DeleteDC(dstDC);
										if (frame_cache.size() >= frame_cache_capacity)
										{
											auto& front = frame_cache.front();
											if (front.bmp)
												DeleteObject(front.bmp);
											frame_cache.pop_front();
										}
										frame_cache.push_back(
											DecodedFrameCacheEntry{ current, cloneBmp, cw, ch, nowTick });
									}
									else if (cloneBmp)
									{
										DeleteObject(cloneBmp);
									}
									SelectObject(srcDC, oldSrc);
									DeleteDC(srcDC);
									ReleaseDC(nullptr, hdcSys);
								}
							}
						}
						if (!drawBmp && f.bmp)
						{
							drawBmp = f.bmp;
							decoded_w = f.width;
							decoded_h = f.height;
							decoded_cache_idx = current;
						}
						if (drawBmp && decoded_w == 0 && decoded_h == 0)
						{
							BITMAP bm2{};
							GetObject(drawBmp, sizeof(bm2), &bm2);
							decoded_w = bm2.bmWidth;
							decoded_h = bm2.bmHeight;
						}
					} // end else (no preload frame)
				}
				bool drewImage = false;
				if (drawBmp)
				{
					HDC		mem = CreateCompatibleDC(hdc);
					HGDIOBJ old = SelectObject(mem, drawBmp);
					StretchBlt(hdc, (int)img_pos_x, (int)img_pos_y, (int)vw, (int)vh, mem, 0, 0,
						decoded_w > 0 ? decoded_w : f.width, decoded_h > 0 ? decoded_h : f.height, SRCCOPY);
					SelectObject(mem, old);
					DeleteDC(mem);
					drewImage = true;
				}
				// Diagnostics overlay (always available via toggle D) or when image missing / mostly black
				if (diagnostics_visible || !drewImage
					|| (drewImage
						&& IsBitmapMostlyBlack(
							drawBmp, decoded_w > 0 ? decoded_w : f.width, decoded_h > 0 ? decoded_h : f.height)))
				{
					uint64_t sz = 0ULL;
					if (video_mode)
					{
						WIN32_FILE_ATTRIBUTE_DATA fad{};
						if (GetFileAttributesExW(video_path.c_str(), GetFileExInfoStandard, &fad))
						{
							ULARGE_INTEGER li;
							li.LowPart = fad.nFileSizeLow;
							li.HighPart = fad.nFileSizeHigh;
							sz = li.QuadPart;
						}
					}
					char buf[640];
					snprintf(buf, sizeof(buf),
						"%s mp4='%ls' size=%llu initHR=0x%08X writeHR=0x%08X openHR=0x%08X seekHR=0x%08X seqHR=0x%08X bmpRetained=%s (D toggles)",
						(!drewImage ? "NO FRAME" : "FRAME"), video_path.c_str(), (unsigned long long)sz,
						(unsigned int)writer_init_hr, (unsigned int)last_write_hr, (unsigned int)reader.OpenHr(),
						(unsigned int)reader.LastSeekHr(), (unsigned int)reader.LastSeqHr(),
						(frames.empty() || !frames[0].bmp ? "no" : "yes"));
					TextOutA(hdc, 15, 15, buf, (int)strlen(buf));
				}
				std::wstringstream wss;
				wss << L"Frame " << current << L"/" << (frames.empty() ? 0 : (frames.size() - 1));
				auto ws = wss.str();
				TextOutW(hdc, 10, H - sb_h - 30, ws.c_str(), (int)ws.size());

				// Draw current frame event labels on bottom right of viewport
				if (current < frames.size() && !frames[current].events.empty())
				{
					const auto& current_events = frames[current].events;
					int			label_x = left_w - 15;	 // Right side with margin
					int			label_y = H - sb_h - 10; // Bottom with margin
					int			line_height = 18;

					// Create font for event labels
					LOGFONTA lf_event{};
					lf_event.lfHeight = -12;
					lf_event.lfWeight = FW_NORMAL;
					lf_event.lfCharSet = DEFAULT_CHARSET;
					lf_event.lfQuality = ANTIALIASED_QUALITY;
					strcpy_s(lf_event.lfFaceName, "Segoe UI");
					HFONT	hEventFont = CreateFontIndirectA(&lf_event);
					HGDIOBJ oldEventFont = SelectObject(hdc, hEventFont);

					SetBkMode(hdc, TRANSPARENT);

					// Draw labels from bottom to top
					for (int i = (int)current_events.size() - 1; i >= 0; --i)
					{
						const auto& e = current_events[i];
						int			event_color_r = (int)(e.color.x * 255);
						int			event_color_g = (int)(e.color.y * 255);
						int			event_color_b = (int)(e.color.z * 255);

						SetTextColor(hdc, RGB(event_color_r, event_color_g, event_color_b));
						std::wstring wname(e.name.begin(), e.name.end());

						// Measure text to right-align it
						SIZE text_size{};
						GetTextExtentPoint32W(hdc, wname.c_str(), (int)wname.size(), &text_size);
						int text_x = label_x - text_size.cx;

						// Draw text
						TextOutW(hdc, text_x, label_y, wname.c_str(), (int)wname.size());
						label_y -= line_height;

						// Stop if we've reached the top of the viewport
						if (label_y < 20)
							break;
					}

					SelectObject(hdc, oldEventFont);
					DeleteObject(hEventFont);
					SetTextColor(hdc, RGB(255, 255, 255));
				}

				DeleteObject(clip);
				SelectClipRgn(hdc, NULL);
			}
			// Right timeline and panels
			int label_gutter = 120;
			// Compute dynamic gutter based on longest key length to avoid cutoff
			size_t longest_key = 0;
			for (auto& kv : plot_data)
				longest_key = std::max(longest_key, kv.first.size());
			for (auto& kv : cat_data)
				longest_key = std::max(longest_key, kv.first.size());
			for (auto& kv : point2d_data)
				longest_key = std::max(longest_key, kv.first.size());
			for (auto& kv : point3d_data)
				longest_key = std::max(longest_key, kv.first.size());
			// transform keys are mirrored into point3d_data when needed; no need to include transform3d_data here
			label_gutter = (int)std::min<size_t>(350, longest_key * 9 + 40);
			// Set viewport to right pane, and clip in device coords to the right area
			POINT oldOrg{};
			SetViewportOrgEx(hdc, left_w, -scroll_pos, &oldOrg);
			HRGN clipR = CreateRectRgn(left_w, 0, W - sb_w, H - sb_h);
			SelectClipRgn(hdc, clipR);
			int	   bottom_y = 20, graph_h = 150;
			int	   g_left = 10, g_right = pane_w - 10 - sb_w;
			int	   view_w = std::max(1, g_right - g_left);
			int	   eff_w = std::max(1, (int)(view_w * zoom_factor));
			double start_frac = (double)scroll_h / (double)eff_w;
			double view_frac = (double)view_w / (double)eff_w;
			size_t n = frames.size();
			// We'll draw in two phases across all types: pinned first, then unpinned.
			// Phase A: pinned numeric + categorical
			HPEN			  pen = CreatePen(PS_SOLID, 1, RGB(220, 220, 220));
			HGDIOBJ			  oldPen = SelectObject(hdc, pen);
			Gdiplus::Graphics gr(hdc);
			gr.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
			// Helper to test filter
			auto keyVisible = [&](const std::string& k) {
				if (search_filter.empty())
					return true;
				std::string low;
				low.reserve(k.size());
				for (char c : k)
					low.push_back((char)tolower((unsigned char)c));
				return low.find(search_filter) != std::string::npos;
				};
			// Numeric plots keys (sorted, used in both phases)
			std::vector<std::string> numeric_keys;
			numeric_keys.reserve(plot_data.size());
			for (auto& kv : plot_data)
				numeric_keys.push_back(kv.first);
			std::stable_sort(numeric_keys.begin(), numeric_keys.end(), [&](const std::string& a, const std::string& b) {
				bool pa = (pinned_keys.count(a) != 0);
				bool pb = (pinned_keys.count(b) != 0);
				if (pa != pb)
					return pa > pb;
				return a < b;
				});
			// Phase A: pinned numeric only
			for (const auto& key : numeric_keys)
			{
				if (pinned_keys.count(key) == 0)
					continue;
				const auto& vals = plot_data[key];
				if (vals.empty())
					continue;
				double mn = *std::min_element(vals.begin(), vals.end()),
					mx = *std::max_element(vals.begin(), vals.end());
				if (mn == mx)
				{
					mn -= 1;
					mx += 1;
				}
				// Get or set custom height for this numeric timeline graph
				int current_graph_h = timeline_numeric_height.count(key) ? timeline_numeric_height[key] : graph_h;
				if (!timeline_numeric_height.count(key)) timeline_numeric_height[key] = current_graph_h;
				// Precompute selection bounds using full frame rectangles
				int sel_sx = -1, sel_ex = -1, sel_axT = bottom_y + 30, sel_axB = bottom_y + current_graph_h;
				int frame_px_sel = std::max(1,
					(int)std::round(((double)(g_right - g_left)) / (double)std::max<size_t>(1, (n > 1 ? n - 1 : 1))
						/ std::max(1e-9, view_frac)));
				if (HasSelection())
				{
					size_t sIdx = 0, eIdx = 0;
					GetSelectionRange(sIdx, eIdx);
					double sxf = (n > 1) ? (double)sIdx / (double)(n - 1) : 0.0;
					double exf = (n > 1) ? (double)eIdx / (double)(n - 1) : 0.0;
					double snx = (sxf - start_frac) / view_frac;
					double enx = (exf - start_frac) / view_frac;
					int center_sx = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, snx)));
					int center_ex = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, enx)));
					int left_start = center_sx - frame_px_sel / 2;
					int right_end = center_ex + frame_px_sel / 2;
					if (right_end < left_start)
						std::swap(right_end, left_start);
					left_start = std::max(g_left, left_start);
					right_end = std::min(g_right, right_end);
					sel_sx = left_start;
					sel_ex = right_end;
				}
				int labelX = 5;
				TextOutA(hdc, labelX, bottom_y, key.c_str(), (int)key.size());
				SIZE sz{};
				GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &sz);
				// Pin next to label (above graph), then value after pin
				const char* pinPinned = "[*]";
				const char* pinUnpinned = "[ ]";
				const char* pinTxt = (pinned_keys.count(key) != 0) ? pinPinned : pinUnpinned;
				SIZE		szPin{};
				GetTextExtentPoint32A(hdc, pinTxt, (int)strlen(pinTxt), &szPin);
				int pinX = labelX + sz.cx + 6;
				TextOutA(hdc, pinX, bottom_y, pinTxt, (int)strlen(pinTxt));
				RECT prc{ left_w + pinX, bottom_y - scroll_pos, left_w + pinX + szPin.cx, bottom_y - scroll_pos + 16 };
				pin_hits.push_back(PinHit{ prc, key });
				std::string valStr;
				SIZE		valSz{};
				if (!vals.empty())
				{
					double			   vcur = vals[std::min(current, vals.size() - 1)];
					std::ostringstream oss;
					oss.setf(std::ios::fixed);
					oss << std::setprecision(3) << "  " << vcur;
					valStr = oss.str();
					COLORREF oldC = GetTextColor(hdc);
					SetTextColor(hdc, RGB(100, 200, 255));
					int valX = pinX + szPin.cx + 6;
					TextOutA(hdc, valX, bottom_y, valStr.c_str(), (int)valStr.size());
					GetTextExtentPoint32A(hdc, valStr.c_str(), (int)valStr.size(), &valSz);
					SetTextColor(hdc, oldC);
				}
				RECT lrc{ left_w + labelX, bottom_y - scroll_pos, left_w + labelX + sz.cx, bottom_y - scroll_pos + 16 };
				label_hits.push_back(LabelHit{ lrc, key, LabelHit::Numeric });
				int axT = bottom_y + 30, axB = bottom_y + current_graph_h;
				// Background fill (timeline background)
				{
					RECT bg{ g_left, axT, g_right, axB };
					HBRUSH br = CreateSolidBrush(RGB(17, 17, 17));
					FillRect(hdc, &bg, br);
					DeleteObject(br);
				}
				// Very faint frame boundary lines if frame width > 1px
				if (frame_px_sel > 1)
				{
					int start_idx = (int)std::floor(start_frac * (n > 1 ? n - 1 : 0));
					int end_idx = (int)std::ceil((start_frac + view_frac) * (n > 1 ? n - 1 : 0));
					start_idx = std::max(0, start_idx);
					end_idx = std::min((int)n - 1, end_idx);
					HPEN penFaint = CreatePen(PS_SOLID, 1, RGB(35, 35, 35));
					HGDIOBJ oldPF = SelectObject(hdc, penFaint);
					for (int i = start_idx; i <= end_idx; ++i)
					{
						double xf = n > 1 ? (double)i / (n - 1) : 0.5;
						double nx = (xf - start_frac) / std::max(1e-9, view_frac);
						if (nx < 0 || nx > 1) continue;
						int center_x = g_left + (int)((g_right - g_left) * nx);
						int frame_start_x = std::max(g_left, center_x - frame_px_sel / 2);
						MoveToEx(hdc, frame_start_x, axT, NULL);
						LineTo(hdc, frame_start_x, axB);
					}
					SelectObject(hdc, oldPF);
					DeleteObject(penFaint);
				}
				// Selection overlay (white box) above background, below red indicator & plot lines
				if (HasSelection() && sel_sx >= 0 && sel_ex > sel_sx)
				{
					int saved = SaveDC(hdc);
					Gdiplus::Graphics go(hdc);
					Gdiplus::SolidBrush sbr(Gdiplus::Color(255, 255, 255, 255));
					go.FillRectangle(&sbr, sel_sx, sel_axT, sel_ex - sel_sx, sel_axB - sel_axT);
					RestoreDC(hdc, saved);
					SetViewportOrgEx(hdc, left_w, -scroll_pos, nullptr);
					HRGN rgn_restore = CreateRectRgn(left_w, 0, W - sb_w, H - sb_h);
					SelectClipRgn(hdc, rgn_restore);
					DeleteObject(rgn_restore);
				}
				// Red current frame indicator aligned to full frame rectangle
				double curf = n > 1 ? (double)current / (n - 1) : 0.5;
				double ncur = (curf - start_frac) / view_frac;
				if (ncur >= 0 && ncur <= 1)
				{
					int center_cx = g_left + (int)((g_right - g_left) * ncur);
					int frame_px = frame_px_sel; // same width as selection frame
					int rx0 = center_cx - frame_px / 2;
					int rx1 = rx0 + frame_px;
					rx0 = std::max(g_left, rx0);
					rx1 = std::min(g_right, rx1);
					RECT r{ rx0, axT, rx1, axB };
					HBRUSH hb = CreateSolidBrush(RGB(240, 60, 60));
					FillRect(hdc, &r, hb);
					DeleteObject(hb);
				}
				// Axis lines (draw after indicator but under plot lines treated as part of plot)
				MoveToEx(hdc, g_left, axB, NULL);
				LineTo(hdc, g_right, axB);
				MoveToEx(hdc, g_left, axT, NULL);
				LineTo(hdc, g_left, axB);
				// Draw segments with dynamic pen (black inside selection, default outside)
				// Optimized: draw horizontal segments where value doesn't change, plus connecting lines
				HPEN   penDefault = CreatePen(PS_SOLID, 1, RGB(220, 220, 220));
				HPEN   penBlack = CreatePen(PS_SOLID, 1, RGB(0, 0, 0));
				size_t i = 0;
				while (i < vals.size())
				{
					// Find the end of the segment where value stays the same
					size_t i_end = i;
					while (i_end + 1 < vals.size() && vals[i_end + 1] == vals[i])
						++i_end;

					// Draw horizontal line from i to i_end (optimized segment)
					double xf0 = n > 1 ? (double)i / (n - 1) : 0.5;
					double xf1 = n > 1 ? (double)i_end / (n - 1) : 0.5;
					double nx0 = (xf0 - start_frac) / view_frac;
					double nx1 = (xf1 - start_frac) / view_frac;

					if (!(nx1 < 0 || nx0 > 1))
					{
						int	   x0 = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx0)));
						int	   x1 = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx1)));
						double yf0 = (vals[i] - mn) / (mx - mn);
						int	   y0 = axB - (int)((axB - axT) * yf0);
						double yf1 = (vals[i_end] - mn) / (mx - mn);
						int	   y1 = axB - (int)((axB - axT) * yf1);
						bool inSel0 = HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x0 >= sel_sx && x0 <= sel_ex;
						bool inSel1 = HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x1 >= sel_sx && x1 <= sel_ex;
						HGDIOBJ oldPenSeg = SelectObject(hdc, (inSel0 && inSel1) ? penBlack : penDefault);
						MoveToEx(hdc, x0, y0, NULL);
						LineTo(hdc, x1, y1);
						SelectObject(hdc, oldPenSeg);
					}

					// Draw connecting line to next segment if it exists
					if (i_end + 1 < vals.size())
					{
						double xf_end = n > 1 ? (double)i_end / (n - 1) : 0.5;
						double xf_next = n > 1 ? (double)(i_end + 1) / (n - 1) : 0.5;
						double nx_end = (xf_end - start_frac) / view_frac;
						double nx_next = (xf_next - start_frac) / view_frac;

						if (!(nx_next < 0 || nx_end > 1))
						{
							int	   x_end = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx_end)));
							int	   x_next = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx_next)));
							double yf_end = (vals[i_end] - mn) / (mx - mn);
							int	   y_end = axB - (int)((axB - axT) * yf_end);
							double yf_next = (vals[i_end + 1] - mn) / (mx - mn);
							int	   y_next = axB - (int)((axB - axT) * yf_next);
							bool   inSel_end =
								HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x_end >= sel_sx && x_end <= sel_ex;
							bool inSel_next = HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x_next >= sel_sx
								&& x_next <= sel_ex;
							HGDIOBJ oldPenConn = SelectObject(hdc, (inSel_end && inSel_next) ? penBlack : penDefault);
							MoveToEx(hdc, x_end, y_end, NULL);
							LineTo(hdc, x_next, y_next);
							SelectObject(hdc, oldPenConn);
						}
					}

					i = i_end + 1;
				}
				DeleteObject(penDefault);
				DeleteObject(penBlack);
				std::ostringstream mnS;
				mnS.setf(std::ios::fixed);
				mnS << std::setprecision(2) << mn;
				std::ostringstream mxS;
				mxS.setf(std::ios::fixed);
				mxS << std::setprecision(2) << mx;
				std::string smn = mnS.str(), smx = mxS.str();
				TextOutA(hdc, g_left + 2, axB - 14, smn.c_str(), (int)smn.size());
				TextOutA(hdc, g_left + 2, axT, smx.c_str(), (int)smx.size());
				std::ostringstream leftIdx;
				leftIdx << (int)std::floor(start_frac * (n > 1 ? n - 1 : 0));
				std::ostringstream rightIdx;
				rightIdx << (int)std::ceil((start_frac + view_frac) * (n > 1 ? n - 1 : 0));
				std::string sL = leftIdx.str(), sR = rightIdx.str();
				TextOutA(hdc, g_left, axB + 2, sL.c_str(), (int)sL.size());
				SIZE sRSZ{};
				GetTextExtentPoint32A(hdc, sR.c_str(), (int)sR.size(), &sRSZ);
				TextOutA(hdc, g_right - sRSZ.cx, axB + 2, sR.c_str(), (int)sR.size());
				// Add resize hit strip at bottom edge (pinned numeric timeline graph)
				{
					RECT rsz{ left_w + g_left, axB - 4 - scroll_pos, left_w + g_right, axB - scroll_pos };
					resize_hits.push_back(ResizeHit{ rsz, key, false, true, true, false });
				}
				bottom_y += current_graph_h + 50; // extra spacing to avoid overlap and keep labels clear
			}
			// Categorical keys (sorted, used in both phases)
			std::vector<std::string> cat_keys;
			cat_keys.reserve(cat_data.size());
			for (auto& kv : cat_data)
				cat_keys.push_back(kv.first);
			std::stable_sort(cat_keys.begin(), cat_keys.end(), [&](const std::string& a, const std::string& b) {
				bool pa = (pinned_keys.count(a) != 0);
				bool pb = (pinned_keys.count(b) != 0);
				if (pa != pb)
					return pa > pb;
				return a < b;
				});
			// Phase A: pinned categorical only
			for (const auto& key : cat_keys)
			{
				if (pinned_keys.count(key) == 0)
					continue;
				const auto& vals = cat_data[key];
				if (vals.empty())
					continue;
				// Get or set custom height for this categorical timeline graph
				int current_graph_h_cat = timeline_categorical_height.count(key) ? timeline_categorical_height[key] : graph_h;
				if (!timeline_categorical_height.count(key)) timeline_categorical_height[key] = current_graph_h_cat;
				int axT = bottom_y + 20, axB = bottom_y + current_graph_h_cat;
				// Background (timeline background)
				{
					RECT bg{ g_left, axT, g_right, axB };
					HBRUSH br = CreateSolidBrush(RGB(17, 17, 17));
					FillRect(hdc, &bg, br);
					DeleteObject(br);
				}
				// Compute frame pixel width then draw faint frame boundary lines (pinned categorical)
				int frame_px_cat = std::max(1,
					(int)std::round(((double)(g_right - g_left)) / (double)std::max<size_t>(1, (n > 1 ? n - 1 : 1))
						/ std::max(1e-9, view_frac)));
				if (frame_px_cat > 1)
				{
					int start_idx = (int)std::floor(start_frac * (n > 1 ? n - 1 : 0));
					int end_idx = (int)std::ceil((start_frac + view_frac) * (n > 1 ? n - 1 : 0));
					start_idx = std::max(0, start_idx);
					end_idx = std::min((int)n - 1, end_idx);
					HPEN penFaint = CreatePen(PS_SOLID, 1, RGB(35, 35, 35));
					HGDIOBJ oldPF = SelectObject(hdc, penFaint);
					for (int i = start_idx; i <= end_idx; ++i)
					{
						double xf = n > 1 ? (double)i / (n - 1) : 0.5;
						double nx = (xf - start_frac) / std::max(1e-9, view_frac);
						if (nx < 0 || nx > 1) continue;
						int center_x = g_left + (int)((g_right - g_left) * nx);
						int frame_start_x = std::max(g_left, center_x - frame_px_cat / 2);
						MoveToEx(hdc, frame_start_x, axT, NULL);
						LineTo(hdc, frame_start_x, axB);
					}
					SelectObject(hdc, oldPF);
					DeleteObject(penFaint);
				}
				// Selection overlay (white) above background, aligned to categorical frame rectangles
				int sel_sx = -1, sel_ex = -1;
				if (HasSelection())
				{
					size_t sIdx = 0, eIdx = 0;
					GetSelectionRange(sIdx, eIdx);
					double sxf = (n > 1) ? (double)sIdx / (double)(n - 1) : 0.0;
					double exf = (n > 1) ? (double)eIdx / (double)(n - 1) : 0.0;
					double snx = (sxf - start_frac) / view_frac;
					double enx = (exf - start_frac) / view_frac;
					int center_sx = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, snx)));
					int center_ex = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, enx)));
					int left_start = center_sx - frame_px_cat / 2;
					int right_end = center_ex + frame_px_cat / 2;
					if (right_end < left_start)
						std::swap(right_end, left_start);
					left_start = std::max(g_left, left_start);
					right_end = std::min(g_right, right_end);
					sel_sx = left_start;
					sel_ex = right_end;
					int saved2 = SaveDC(hdc);
					Gdiplus::Graphics go2(hdc);
					Gdiplus::SolidBrush sbr(Gdiplus::Color(255, 255, 255, 255));
					go2.FillRectangle(&sbr, sel_sx, axT, sel_ex - sel_sx, axB - axT);
					RestoreDC(hdc, saved2);
					SetViewportOrgEx(hdc, left_w, -scroll_pos, nullptr);
					HRGN rgn_restore2 = CreateRectRgn(left_w, 0, W - sb_w, H - sb_h);
					SelectClipRgn(hdc, rgn_restore2);
					DeleteObject(rgn_restore2);
				}
				// Red current frame indicator below plot lines layer aligned to frame rectangle
				double curf_cat = n > 1 ? (double)current / (n - 1) : 0.5;
				double ncur_cat = (curf_cat - start_frac) / view_frac;
				if (ncur_cat >= 0 && ncur_cat <= 1)
				{
					int center_cx = g_left + (int)((g_right - g_left) * ncur_cat);
					int frame_px = frame_px_cat;
					int rx0 = center_cx - frame_px / 2;
					int rx1 = rx0 + frame_px;
					rx0 = std::max(g_left, rx0);
					rx1 = std::min(g_right, rx1);
					RECT r{ rx0, axT, rx1, axB };
					HBRUSH hb = CreateSolidBrush(RGB(240, 60, 60));
					FillRect(hdc, &r, hb);
					DeleteObject(hb);
				}
				// Axis baseline (plot layer) after indicator
				MoveToEx(hdc, g_left, axB, NULL);
				LineTo(hdc, g_right, axB);
				int labelX = 5;
				TextOutA(hdc, labelX, bottom_y, key.c_str(), (int)key.size());
				SIZE szK{};
				GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szK);
				const char* pinPinnedCat = "[*]";
				const char* pinUnpinnedCat = "[ ]";
				const char* pinTxtCat = (pinned_keys.count(key) != 0) ? pinPinnedCat : pinUnpinnedCat;
				SIZE		szPinCat{};
				GetTextExtentPoint32A(hdc, pinTxtCat, (int)strlen(pinTxtCat), &szPinCat);
				int pinX = labelX + szK.cx + 6;
				TextOutA(hdc, pinX, bottom_y, pinTxtCat, (int)strlen(pinTxtCat));
				RECT prc{ left_w + pinX, bottom_y - scroll_pos, left_w + pinX + szPinCat.cx,
					bottom_y - scroll_pos + 16 };
				pin_hits.push_back(PinHit{ prc, key });
				std::map<std::string, int> idx;
				std::vector<std::string>   levels;
				for (auto& v : vals)
					if (!idx.count(v))
					{
						idx[v] = (int)levels.size();
						levels.push_back(v);
					}
				int	   L = std::max(1, (int)levels.size());
				double step = (axB - axT) / (double)L;
				int	   curIdx = -1;
				if (!vals.empty())
				{
					auto it = idx.find(vals[std::min(current, vals.size() - 1)]);
					if (it != idx.end())
						curIdx = it->second;
				}
				for (int i = 0; i < L; ++i)
				{
					int		 y = axT + (int)((i + 0.5) * step);
					COLORREF oldC = GetTextColor(hdc);
					if (i == curIdx)
						SetTextColor(hdc, RGB(100, 200, 255));
					// Draw categorical level labels just inside graph left edge
					TextOutA(hdc, g_left + 2, y - 8, levels[i].c_str(), (int)levels[i].size());
					SetTextColor(hdc, oldC);
				}
				RECT lrc{ left_w + labelX, bottom_y - scroll_pos, left_w + labelX + szK.cx,
					bottom_y - scroll_pos + 16 };
				label_hits.push_back(LabelHit{ lrc, key, LabelHit::Categorical });
				auto y_for = [&](const std::string& v) {
					int id = idx.count(v) ? idx[v] : 0;
					return axT + (int)((id + 0.5) * step);
					};
				HPEN penDefaultCat = CreatePen(PS_SOLID, 1, RGB(220, 220, 220));
				HPEN penBlackCat = CreatePen(PS_SOLID, 1, RGB(0, 0, 0));
				for (size_t i = 0; i + 1 < vals.size(); ++i)
				{
					double xf0 = n > 1 ? (double)i / (n - 1) : 0.5, xf1 = n > 1 ? (double)(i + 1) / (n - 1) : 0.5;
					double nx0 = (xf0 - start_frac) / view_frac, nx1 = (xf1 - start_frac) / view_frac;
					if (nx1 < 0 || nx0 > 1)
						continue;
					int		x0 = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx0)));
					int		x1 = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx1)));
					int		y0 = y_for(vals[i]);
					int		y1 = y_for(vals[i + 1]);
					bool	inSel0 = HasSelection() && sel_sx >= 0 && x0 >= sel_sx && x0 <= sel_ex;
					bool	inSel1 = HasSelection() && sel_sx >= 0 && x1 >= sel_sx && x1 <= sel_ex;
					HGDIOBJ oldPenSeg = SelectObject(hdc, (inSel0 && inSel1) ? penBlackCat : penDefaultCat);
					MoveToEx(hdc, x0, y0, NULL);
					LineTo(hdc, x1, y0);
					if (y1 != y0 && nx1 >= 0 && nx1 <= 1)
					{
						MoveToEx(hdc, x1, y0, NULL);
						LineTo(hdc, x1, y1);
					}
					SelectObject(hdc, oldPenSeg);
				}
				DeleteObject(penDefaultCat);
				DeleteObject(penBlackCat);
				// Add resize hit strip at bottom edge (pinned categorical timeline graph)
				{
					RECT rsz{ left_w + g_left, axB - 4 - scroll_pos, left_w + g_right, axB - scroll_pos };
					resize_hits.push_back(ResizeHit{ rsz, key, false, true, false, true });
				}
				bottom_y += current_graph_h_cat + 40;
			}
			// Close viewport to draw 2D/3D pinned phase next
			SelectObject(hdc, oldPen);
			DeleteObject(pen);
			SetViewportOrgEx(hdc, oldOrg.x, oldOrg.y, nullptr);
			DeleteObject(clipR);
			SelectClipRgn(hdc, NULL);
			// Reapply right-pane viewport & clip for pinned 2D/3D so selection cannot shift drawing left
			POINT oldOrg2{}; // store original (likely 0,0) again for later restoration
			SetViewportOrgEx(hdc, left_w, -scroll_pos, &oldOrg2);
			HRGN clipR_pinnedSpatial = CreateRectRgn(left_w, 0, W - sb_w, H - sb_h);
			SelectClipRgn(hdc, clipR_pinnedSpatial);
			// 2D panels (double drawing size) - Phase A: pinned only
			std::vector<std::string> p2_keys;
			p2_keys.reserve(point2d_data.size());
			for (auto& kv : point2d_data)
				p2_keys.push_back(kv.first);
			std::stable_sort(p2_keys.begin(), p2_keys.end(), [&](const std::string& a, const std::string& b) {
				bool pa = (pinned_keys.count(a) != 0);
				bool pb = (pinned_keys.count(b) != 0);
				if (pa != pb)
					return pa > pb;
				return a < b;
				});
			for (const auto& key : p2_keys)
			{
				if (pinned_keys.count(key) == 0)
					continue;
				auto& vec = point2d_data[key];
				int	  ph = panel2d_height.count(key) ? panel2d_height[key] : (graph_h * 2);
				if (!panel2d_height.count(key)) panel2d_height[key] = ph;
				int	  size = std::min(g_right - g_left, ph - 20);
				int	  margin = 10;
				int	  cx = g_left + (g_right - g_left - size) / 2;
				int	  cy = bottom_y + 20 + (ph - 20 - size) / 2;
				if ((pinned_keys.count(key) == 0) && !search_filter.empty())
				{
					std::string low;
					low.reserve(key.size());
					for (char c : key)
						low.push_back((char)tolower((unsigned char)c));
					if (low.find(search_filter) == std::string::npos)
					{
						bottom_y += ph + 30;
						continue;
					}
				}
				HGDIOBJ oldBr = SelectObject(hdc, GetStockObject(NULL_BRUSH));
				HPEN	axP = CreatePen(PS_SOLID, 1, RGB(200, 200, 200));
				HGDIOBJ op = SelectObject(hdc, axP);
				// Background fill for 2D panel
				{
					// Viewport origin already offset by (left_w, -scroll_pos)
					RECT	panel{ cx, cy, cx + size, cy + size };
					HBRUSH br = CreateSolidBrush(RGB(17, 17, 17));
					FillRect(hdc, &panel, br);
					DeleteObject(br);
				}
				// Resize hit strip (bottom edge)
				{
					// Store in client coords (add left_w, subtract scroll_pos) for hit testing
					RECT rsz{ left_w + cx, cy + size - 4 - scroll_pos, left_w + cx + size, cy + size - scroll_pos };
					resize_hits.push_back(ResizeHit{ rsz, key, false, true });
				}
				// Spatial panel hit area (for panning)
				{
					int axL = cx + margin, axT = cy + margin;
					int drawableSize = size - 2 * margin;
					RECT spatialRc{ left_w + axL, axT - scroll_pos, left_w + axL + drawableSize, axT - scroll_pos + drawableSize };
					spatial_hits.push_back(SpatialHit{ spatialRc, key, false, size, margin });
				}
				Rectangle(hdc, cx, cy, cx + size, cy + size);
				int axL = cx + margin, axR = cx + size - margin, axT = cy + margin,
					axB = cy + size - margin;
				MoveToEx(hdc, axL, axB, NULL);
				LineTo(hdc, axR, axB);
				MoveToEx(hdc, axL, axB, NULL);
				LineTo(hdc, axL, axT);
				SelectObject(hdc, op);
				DeleteObject(axP);
				SelectObject(hdc, oldBr);
				// key + current 2D value (colored)
				int labelX2 = 5;
				// TextOut with viewport origin applied
				TextOutA(hdc, labelX2, bottom_y, key.c_str(), (int)key.size());
				SIZE szk{};
				GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szk);
				const char* pinPinned2D = "[*]";
				const char* pinUnpinned2D = "[ ]";
				const char* pinTxt2D = (pinned_keys.count(key) != 0) ? pinPinned2D : pinUnpinned2D;
				SIZE		szPin2D{};
				GetTextExtentPoint32A(hdc, pinTxt2D, (int)strlen(pinTxt2D), &szPin2D);
				int pinX2D_abs = labelX2 + szk.cx + 6;
				TextOutA(hdc, pinX2D_abs, bottom_y, pinTxt2D, (int)strlen(pinTxt2D));
				// Hit rect needs client coords -> add left_w and subtract scroll_pos
				RECT prc2D{ left_w + pinX2D_abs, bottom_y - scroll_pos, left_w + pinX2D_abs + szPin2D.cx, bottom_y - scroll_pos + 16 };
				pin_hits.push_back(PinHit{ prc2D, key });
				if (!vec.empty())
				{
					const auto& pcur = vec[std::min(current, vec.size() - 1)];
					std::ostringstream oss;
					oss.setf(std::ios::fixed);
					oss << std::setprecision(3) << "  (" << pcur.x << ", " << pcur.y << ")";
					auto	 s = oss.str();
					COLORREF oldC = GetTextColor(hdc);
					SetTextColor(hdc, RGB(100, 200, 255));
					int valX = pinX2D_abs + szPin2D.cx + 6;
					TextOutA(hdc, valX, bottom_y, s.c_str(), (int)s.size());
					SetTextColor(hdc, oldC);
				}
				if (!vec.empty())
				{
					auto rf = range2d[key];
					auto pcur = vec[std::min(current, vec.size() - 1)];
					// Use absolute center decoupled from current point
					auto& ctr = panel2d_center[key];
					if (panel2d_center.find(key) == panel2d_center.end()) ctr = Vec2f{ pcur.x, pcur.y };
					auto make_window = [&](float center, float fmin, float fmax) {
						float w = (fmax - fmin) / (float)std::max(1.0, spatial_zoom);
						if (w < 1e-4f)
							w = 1e-4f;
						float mn = center - w * 0.5f;
						float mx = center + w * 0.5f;
						if (mn < fmin)
						{
							mn = fmin;
							mx = mn + w;
						}
						if (mx > fmax)
						{
							mx = fmax;
							mn = mx - w;
						}
						return std::pair<float, float>(mn, mx);
						};
					auto wx = make_window(ctr.x, rf.minx, rf.maxx);
					auto wy = make_window(ctr.y, rf.miny, rf.maxy);
					// Edge range labels
					std::ostringstream xminS;
					xminS.setf(std::ios::fixed);
					xminS << std::setprecision(2) << wx.first;
					std::ostringstream xmaxS;
					xmaxS.setf(std::ios::fixed);
					xmaxS << std::setprecision(2) << wx.second;
					std::string sxmin = xminS.str(), sxmax = xmaxS.str();
					// Outside square: X min/max below bottom, Y max above top, Y min below bottom (left)
					int	 leftEdge = left_w + cx;
					int	 rightEdge = left_w + cx + size;
					int	 topEdge = cy - scroll_pos;
					int	 bottomEdge = cy + size - scroll_pos;
					SIZE sxmaxSz{};
					GetTextExtentPoint32A(hdc, sxmax.c_str(), (int)sxmax.size(), &sxmaxSz);
					TextOutA(hdc, leftEdge + margin, bottomEdge + 2, sxmin.c_str(), (int)sxmin.size());
					TextOutA(hdc, rightEdge - margin - sxmaxSz.cx, bottomEdge + 2, sxmax.c_str(), (int)sxmax.size());
					std::ostringstream yminS;
					yminS.setf(std::ios::fixed);
					yminS << std::setprecision(2) << wy.first;
					std::ostringstream ymaxS;
					ymaxS.setf(std::ios::fixed);
					ymaxS << std::setprecision(2) << wy.second;
					std::string symin = yminS.str(), symax = ymaxS.str();
					SIZE		symaxSz{};
					GetTextExtentPoint32A(hdc, symax.c_str(), (int)symax.size(), &symaxSz);
					TextOutA(hdc, leftEdge + margin, topEdge - 16, symax.c_str(), (int)symax.size());
					TextOutA(hdc, leftEdge + margin + 80, bottomEdge + 2, symin.c_str(), (int)symin.size());
					RECT lrc{ left_w + labelX2, bottom_y - scroll_pos, left_w + labelX2 + szk.cx,
						bottom_y - scroll_pos + 16 }; // client coords for hit
					label_hits.push_back(LabelHit{ lrc, key, LabelHit::Point2D });
					Gdiplus::Graphics g(hdc);
					g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
					size_t npts = vec.size(), c = current;
					size_t start = (c > 50 ? c - 50 : 0);
					size_t end = std::min(npts - 1, c + 50);
					size_t span = (end >= start ? (end - start) : 0);
					// Draw connecting lines between consecutive valid points
					Gdiplus::Pen penLines(Gdiplus::Color(120, 140, 140, 140), 1.0f);
					Gdiplus::PointF prevPt(0, 0);
					bool hasPrev = false;
					for (size_t i = start; i <= end; ++i)
					{
						const auto& p = vec[i];
						if (p.x < wx.first || p.x > wx.second || p.y < wy.first || p.y > wy.second)
						{
							hasPrev = false;
							continue;
						}
						float nx = (p.x - wx.first) / std::max(0.0001f, (wx.second - wx.first));
						float ny = (p.y - wy.first) / std::max(0.0001f, (wy.second - wy.first));
						int px = cx + margin + (int)((size - 2 * margin) * nx);
						int py = cy + (size - margin) - (int)((size - 2 * margin) * ny);
						Gdiplus::PointF curPt((Gdiplus::REAL)px, (Gdiplus::REAL)py);
						if (hasPrev)
							g.DrawLine(&penLines, prevPt, curPt);
						prevPt = curPt;
						hasPrev = true;
					}
					// Draw points (second pass for overlap clarity)
					for (size_t i = start; i <= end; ++i)
					{
						const auto& p = vec[i];
						if (p.x < wx.first || p.x > wx.second || p.y < wy.first || p.y > wy.second)
							continue;
						float nx = (p.x - wx.first) / std::max(0.0001f, (wx.second - wx.first));
						float ny = (p.y - wy.first) / std::max(0.0001f, (wy.second - wy.first));
						int px = cx + margin + (int)((size - 2 * margin) * nx);
						int py = cy + (size - margin) - (int)((size - 2 * margin) * ny);
						size_t dist = (i > c ? i - c : c - i);
						// Stronger fade: use fixed distance fade instead of normalized
						double fadeFactor = std::max(0.0, 1.0 - (double)dist / 20.0);
						int alpha = (i == c) ? 255 : (int)(20 + 235.0 * fadeFactor);
						alpha = std::clamp(alpha, 20, 255);
						if (i == c)
						{
							Gdiplus::SolidBrush cur(Gdiplus::Color(255, 240, 60, 60));
							g.FillEllipse(&cur, (Gdiplus::REAL)(px - 5), (Gdiplus::REAL)(py - 5), 10.0f, 10.0f);
						}
						else
						{
							Gdiplus::SolidBrush hist(Gdiplus::Color(alpha, 180, 180, 180));
							g.FillEllipse(&hist, (Gdiplus::REAL)(px - 2), (Gdiplus::REAL)(py - 2), 4.0f, 4.0f);
						}
					}
				}
				bottom_y += ph + 40;
			}
			// 3D panels (points) (double drawing size) - Phase A: pinned only
			std::vector<std::string> p3_keys;
			p3_keys.reserve(point3d_data.size());
			for (auto& kv : point3d_data)
				p3_keys.push_back(kv.first);
			std::stable_sort(p3_keys.begin(), p3_keys.end(), [&](const std::string& a, const std::string& b) {
				bool pa = (pinned_keys.count(a) != 0);
				bool pb = (pinned_keys.count(b) != 0);
				if (pa != pb)
					return pa > pb;
				return a < b;
				});
			for (const auto& key : p3_keys)
			{
				if (pinned_keys.count(key) == 0)
					continue;
				auto& vec = point3d_data[key];
				int	  ph = panel3d_height.count(key) ? panel3d_height[key] : (graph_h * 2);
				if (!panel3d_height.count(key)) panel3d_height[key] = ph;
				int	  size = std::min(g_right - g_left, ph - 20);
				int	  margin = 10;
				int	  cx = g_left + (g_right - g_left - size) / 2;
				int	  cy = bottom_y + 20 + (ph - 20 - size) / 2;
				if ((pinned_keys.count(key) == 0) && !search_filter.empty())
				{
					std::string low;
					low.reserve(key.size());
					for (char c : key)
						low.push_back((char)tolower((unsigned char)c));
					if (low.find(search_filter) == std::string::npos)
					{
						bottom_y += ph + 30;
						continue;
					}
				}
				HGDIOBJ oldBr = SelectObject(hdc, GetStockObject(NULL_BRUSH));
				HPEN	boxP = CreatePen(PS_SOLID, 1, RGB(70, 70, 70));
				HGDIOBJ op = SelectObject(hdc, boxP);
				// Background fill for 3D panel
				{
					RECT	panel{ cx, cy, cx + size, cy + size }; // viewport origin handles offsets
					HBRUSH br = CreateSolidBrush(RGB(17, 17, 17));
					FillRect(hdc, &panel, br);
					DeleteObject(br);
				}
				// Resize hit strip bottom edge (3D)
				{
					RECT rsz{ left_w + cx, cy + size - 4 - scroll_pos, left_w + cx + size, cy + size - scroll_pos };
					resize_hits.push_back(ResizeHit{ rsz, key, true, true });
				}
				// Spatial panel hit area for 3D (for panning)
				{
					int axL = cx + margin, axT = cy + margin;
					int drawableSize = size - 2 * margin;
					RECT spatialRc{ left_w + axL, axT - scroll_pos, left_w + axL + drawableSize, axT - scroll_pos + drawableSize };
					spatial_hits.push_back(SpatialHit{ spatialRc, key, true, size, margin });
				}
				Rectangle(hdc, cx, cy, cx + size, cy + size);
				auto mapIso = [&](float xn, float yn, float zn, int& ox, int& oy) {
					// Rotate around cube center (0.5,0.5,0.5) using quaternion view orientation
					double x = xn - 0.5, y = yn - 0.5, z = zn - 0.5;
					qRotateVec(view_q, x, y, z);
					float px, py;
					project_iso((float)(x + 0.5), (float)(y + 0.5), (float)(z + 0.5), px, py);
					ox = left_w + cx + margin + (int)((size - 2 * margin) * px);
					oy = cy - scroll_pos + margin + (int)((size - 2 * margin) * py);
					};
				// Removed large coordinate axes & ticks; rely solely on corner gizmo for orientation.
				// key + current 3D value (colored)
				std::string base3d = key + " (3D)";
				int			labelX3 = 5;
				TextOutA(hdc, left_w + labelX3, bottom_y - scroll_pos, base3d.c_str(), (int)base3d.size());
				SIZE szk{};
				GetTextExtentPoint32A(hdc, base3d.c_str(), (int)base3d.size(), &szk);
				const char* pinPinned3D = "[*]";
				const char* pinUnpinned3D = "[ ]";
				const char* pinTxt3 = (pinned_keys.count(key) != 0) ? pinPinned3D : pinUnpinned3D;
				SIZE		szPin3{};
				GetTextExtentPoint32A(hdc, pinTxt3, (int)strlen(pinTxt3), &szPin3);
				int pinX3_abs = left_w + labelX3 + szk.cx + 6;
				TextOutA(hdc, pinX3_abs, bottom_y - scroll_pos, pinTxt3, (int)strlen(pinTxt3));
				RECT prc3{ pinX3_abs, bottom_y - scroll_pos, pinX3_abs + szPin3.cx, bottom_y - scroll_pos + 16 };
				pin_hits.push_back(PinHit{ prc3, key });
				if (!vec.empty())
				{
					const auto& pcur = vec[std::min(current, vec.size() - 1)];
					std::ostringstream oss;
					oss.setf(std::ios::fixed);
					oss << std::setprecision(3) << "  (" << pcur.x << ", " << pcur.y << ", " << pcur.z << ")";
					auto	 s = oss.str();
					COLORREF oldC = GetTextColor(hdc);
					SetTextColor(hdc, RGB(100, 200, 255));
					int valX = pinX3_abs + szPin3.cx + 8;
					TextOutA(hdc, valX, bottom_y - scroll_pos, s.c_str(), (int)s.size());
					SetTextColor(hdc, oldC);
				}

				if (!vec.empty())
				{
					auto rf = range3d[key];
					auto& ctr3 = panel3d_center[key];
					if (panel3d_center.find(key) == panel3d_center.end())
					{
						const auto& defp = vec[std::min(current, vec.size() - 1)];
						ctr3 = Vec3f_offset{ defp.x, defp.y, defp.z };
					}
					auto make_window = [&](float center, float fmin, float fmax) {
						float w = (fmax - fmin) / (float)std::max(1.0, spatial_zoom);
						if (w < 1e-4f)
							w = 1e-4f;
						float mn = center - w * 0.5f;
						float mx = center + w * 0.5f;
						if (mn < fmin)
						{
							mn = fmin;
							mx = mn + w;
						}
						if (mx > fmax)
						{
							mx = fmax;
							mn = mx - w;
						}
						return std::pair<float, float>(mn, mx);
						};
					size_t		cidx = current;
					const auto& p0 = vec[cidx];
					auto		wx = make_window(ctr3.x, rf.minx, rf.maxx);
					auto		wy = make_window(ctr3.y, rf.miny, rf.maxy);
					auto		wz = make_window(ctr3.z, rf.minz, rf.maxz);
					// Edge range labels (min bottom-left, max top-left inside panel)
					std::ostringstream minsLine;
					minsLine.setf(std::ios::fixed);
					minsLine << std::setprecision(2) << "min(" << wx.first << "," << wy.first << "," << wz.first << ")";
					std::ostringstream maxsLine;
					maxsLine.setf(std::ios::fixed);
					maxsLine << std::setprecision(2) << "max(" << wx.second << "," << wy.second << "," << wz.second
						<< ")";
					int topEdge = cy - scroll_pos;
					int bottomEdge = cy + size - scroll_pos;
					int leftEdge = left_w + cx;
					// Place min below bottom, max above top
					TextOutA(
						hdc, leftEdge + margin, bottomEdge + 2, minsLine.str().c_str(), (int)minsLine.str().size());
					TextOutA(hdc, leftEdge + margin, topEdge - 16, maxsLine.str().c_str(), (int)maxsLine.str().size());
					SIZE szkRange{};
					GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szkRange);
					RECT lrc{ left_w + labelX3, bottom_y - scroll_pos, left_w + labelX3 + szkRange.cx,
						bottom_y - scroll_pos + 16 };
					label_hits.push_back(LabelHit{ lrc, key, LabelHit::Point3D });
					auto norm = [&](float v, const std::pair<float, float>& w) {
						return (v - w.first) / std::max(0.0001f, (w.second - w.first));
						};
					auto  clamp01 = [&](float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); };
					float nx0 = clamp01(norm(p0.x, wx));
					float ny0 = clamp01(norm(p0.y, wy));
					float nz0 = clamp01(norm(p0.z, wz));
					int	  bx, by;
					mapIso(nx0, ny0, nz0, bx, by);
					// also draw recent points
					Gdiplus::Graphics g(hdc);
					g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
					size_t npts = vec.size(), c = current;
					size_t start = (c > 50 ? c - 50 : 0);
					size_t end = std::min(npts - 1, c + 50);
					size_t span = (end >= start ? (end - start) : 0);
					Gdiplus::Pen penLines3(Gdiplus::Color(120, 140, 140, 140), 1.0f);
					bool hasPrev3 = false;
					Gdiplus::PointF prevPt3;
					for (size_t i = start; i <= end; ++i)
					{
						const auto& p = vec[i];
						if (p.x < wx.first || p.x > wx.second || p.y < wy.first || p.y > wy.second || p.z < wz.first || p.z > wz.second)
						{
							hasPrev3 = false;
							continue;
						}
						float nx = clamp01(norm(p.x, wx));
						float ny = clamp01(norm(p.y, wy));
						float nz = clamp01(norm(p.z, wz));
						int ix, iy2; mapIso(nx, ny, nz, ix, iy2);
						Gdiplus::PointF currPt3((Gdiplus::REAL)ix, (Gdiplus::REAL)iy2);
						if (hasPrev3)
							g.DrawLine(&penLines3, prevPt3, currPt3);
						prevPt3 = currPt3;
						hasPrev3 = true;
					}
					for (size_t i = start; i <= end; ++i)
					{
						const auto& p = vec[i];
						if (p.x < wx.first || p.x > wx.second || p.y < wy.first || p.y > wy.second || p.z < wz.first || p.z > wz.second)
							continue;
						float nx = clamp01(norm(p.x, wx));
						float ny = clamp01(norm(p.y, wy));
						float nz = clamp01(norm(p.z, wz));
						int ix, iy2; mapIso(nx, ny, nz, ix, iy2);
						size_t dist = (i > c ? i - c : c - i);
						double fadeFactor = std::max(0.0, 1.0 - (double)dist / 20.0);
						int alpha = (i == c) ? 255 : (int)(20 + 235.0 * fadeFactor);
						alpha = std::clamp(alpha, 20, 255);
						if (i == c)
						{
							Gdiplus::SolidBrush cur(Gdiplus::Color(255, 240, 60, 60));
							g.FillEllipse(&cur, (Gdiplus::REAL)(ix - 5), (Gdiplus::REAL)(iy2 - 5), 10.0f, 10.0f);
						}
						else
						{
							Gdiplus::SolidBrush hist(Gdiplus::Color(alpha, 180, 180, 180));
							g.FillEllipse(&hist, (Gdiplus::REAL)(ix - 2), (Gdiplus::REAL)(iy2 - 2), 4.0f, 4.0f);
						}
					}
					// Overlay single forward arrow if a matching transform exists (forward = X basis)
					auto tfIt = transform3d_data.find(key);
					if (tfIt != transform3d_data.end() && cidx < tfIt->second.size())
					{
						const Transform3D& T = tfIt->second[cidx];
						Vec3f			   Xb, Yb, Zb;
						eulerToBasis(T.rot_deg, Xb, Yb, Zb);
						float wxw = wx.second - wx.first, wyw = wy.second - wy.first, wzw = wz.second - wz.first;
						float wmax = std::max(wxw, std::max(wyw, wzw));
						if (wmax <= 0.0001f)
							wmax = 1.0f;
						float len = 0.15f * wmax;
						Vec3f pend{ T.pos.x + Xb.x * len, T.pos.y + Xb.y * len, T.pos.z + Xb.z * len };
						auto  sn = [&](float v, const std::pair<float, float>& w) {
							return clamp01((v - w.first) / std::max(0.0001f, (w.second - w.first)));
							};
						int sx0, sy0, sx1, sy1;
						mapIso(sn(T.pos.x, wx), sn(T.pos.y, wy), sn(T.pos.z, wz), sx0, sy0);
						mapIso(sn(pend.x, wx), sn(pend.y, wy), sn(pend.z, wz), sx1, sy1);
						HPEN	par = CreatePen(PS_SOLID, 3, RGB(255, 200, 0));
						HGDIOBJ opar = SelectObject(hdc, par);
						MoveToEx(hdc, sx0, sy0, NULL);
						LineTo(hdc, sx1, sy1);
						double dx = (double)(sx1 - sx0), dy = (double)(sy1 - sy0);
						double Ls = std::sqrt(dx * dx + dy * dy);
						if (Ls > 0.001)
						{
							double ux = dx / Ls, uy = dy / Ls;
							double ah = 10.0, aw = 6.0;
							auto   head = [&](double sgn) {
								int hx = (int)(sx1 - ux * ah - uy * aw * sgn);
								int hy = (int)(sy1 - uy * ah + ux * aw * sgn);
								MoveToEx(hdc, sx1, sy1, NULL);
								LineTo(hdc, hx, hy);
								};
							head(+1.0);
							head(-1.0);
						}
						SelectObject(hdc, opar);
						DeleteObject(par);
					}
					// Corner axis gizmo (bottom-left of panel) small size 50px, unaffected by scroll zoom window ranges
					int	 gizSize = 42;
					int	 gizMargin = 12;
					int	 gizOX = cx + gizMargin + 6;
					int	 gizOY = cy + size - gizSize - gizMargin - 6;
					auto drawGizmo = [&]() {
						double vx[3] = { 1, 0, 0 }, vy[3] = { 0, 1, 0 }, vz[3] = { 0, 0, 1 };
						qRotateVec(view_q, vx[0], vx[1], vx[2]);
						qRotateVec(view_q, vy[0], vy[1], vy[2]);
						qRotateVec(view_q, vz[0], vz[1], vz[2]);
						auto proj2 = [&](double X, double Y, double Z, int& ox, int& oy) {
							ox = gizOX + (int)((X * 0.5 + 0.5) * gizSize);
							oy = gizOY + (int)((-Y * 0.5 + 0.5) * gizSize);
							};
						int ax, ay;
						proj2(0, 0, 0, ax, ay);
						int xax, xay, yax, yay, zax, zay;
						proj2(vx[0], vx[1], vx[2], xax, xay);
						proj2(vy[0], vy[1], vy[2], yax, yay);
						proj2(vz[0], vz[1], vz[2], zax, zay);
						HPEN	px2 = CreatePen(PS_SOLID, 2, RGB(255, 0, 0));
						HPEN	py2 = CreatePen(PS_SOLID, 2, RGB(0, 255, 0));
						HPEN	pz2 = CreatePen(PS_SOLID, 2, RGB(0, 128, 255));
						HGDIOBJ oldA = SelectObject(hdc, px2);
						MoveToEx(hdc, ax, ay, NULL);
						LineTo(hdc, xax, xay);
						SelectObject(hdc, py2);
						MoveToEx(hdc, ax, ay, NULL);
						LineTo(hdc, yax, yay);
						SelectObject(hdc, pz2);
						MoveToEx(hdc, ax, ay, NULL);
						LineTo(hdc, zax, zay);
						SelectObject(hdc, oldA);
						DeleteObject(px2);
						DeleteObject(py2);
						DeleteObject(pz2);
						TextOutA(hdc, xax + 2, xay - 10, "X", 1);
						TextOutA(hdc, yax + 2, yay - 10, "Y", 1);
						TextOutA(hdc, zax + 2, zay - 10, "Z", 1);
						};
					drawGizmo();
				}
				SelectObject(hdc, op);
				DeleteObject(boxP);
				SelectObject(hdc, oldBr);
				bottom_y += ph + 40;
			}
			// Restore original viewport before starting unpinned phase; drop pinned spatial clip
			SelectClipRgn(hdc, NULL);
			SetViewportOrgEx(hdc, oldOrg2.x, oldOrg2.y, nullptr);
			DeleteObject(clipR_pinnedSpatial);

			// Events timeline: draw it now so it appears below pinned items but above everything else
			if (max_events_per_frame > 0)
			{
				// Open right-pane viewport and clip to ensure proper positioning and visibility
				POINT oldOrgEv{};
				SetViewportOrgEx(hdc, left_w, -scroll_pos, &oldOrgEv);
				HRGN clipR_events = CreateRectRgn(left_w, 0, W - sb_w, H - sb_h);
				SelectClipRgn(hdc, clipR_events);

				// Calculate height dynamically: check if labels or dots will be shown
				// Use frame width to determine if labels can fit
				int	 frame_px_width = std::max(1,
					(int)std::round(((double)(g_right - g_left)) / (double)std::max<size_t>(1, (n > 1 ? n - 1 : 1))
						/ std::max(1e-9, view_frac)));
				bool will_show_labels = (frame_px_width >= 20);
				int	 events_h;
				if (will_show_labels)
					events_h = std::max(60, (int)(max_event_name_length * 8 + 30)); // Height for labels
				else
					events_h =
					std::max(30, max_events_per_frame * 8 + 20); // Height for dots (8px spacing * count + margin)
				int axT = bottom_y + 20, axB = bottom_y + events_h;

				// Title
				TextOutA(hdc, 5, bottom_y, "Events", 6);

				// Background
				RECT   rBox{ g_left, axT, g_right, axB };
				HBRUSH brBox = CreateSolidBrush(RGB(17, 17, 17));
				FillRect(hdc, &rBox, brBox);
				DeleteObject(brBox);

				// Outline
				HPEN	penBox = CreatePen(PS_SOLID, 1, RGB(100, 100, 100));
				HGDIOBJ oldPenBox = SelectObject(hdc, penBox);
				MoveToEx(hdc, g_left, axT, NULL);
				LineTo(hdc, g_right, axT);
				MoveToEx(hdc, g_left, axB, NULL);
				LineTo(hdc, g_right, axB);
				MoveToEx(hdc, g_left, axT, NULL);
				LineTo(hdc, g_left, axB);
				MoveToEx(hdc, g_right, axT, NULL);
				LineTo(hdc, g_right, axB);
				SelectObject(hdc, oldPenBox);
				DeleteObject(penBox);

				// Visible frame range (reuse existing n/start_frac/view_frac from earlier calculations)
				int start_idx = (int)std::floor(start_frac * (n > 1 ? n - 1 : 0));
				int end_idx = (int)std::ceil((start_frac + view_frac) * (n > 1 ? n - 1 : 0));
				if (start_idx < 0)
					start_idx = 0;
				if (end_idx >= (int)n)
					end_idx = (int)n - 1;

				// Draw faint lines for ALL frames and highlight current frame
				for (int i = start_idx; i <= end_idx; ++i)
				{
					if (i != (int)current)
						continue;

					double xf = n > 1 ? (double)i / (n - 1) : 0.5;
					double nx = (xf - start_frac) / std::max(1e-9, view_frac);
					if (nx < 0 || nx > 1)
						continue;
					int center_x = g_left + (int)((g_right - g_left) * nx);

					int frame_start_x = std::max(g_left, center_x - frame_px_width / 2);
					int frame_end_x = std::min(g_right, frame_start_x + frame_px_width);

					RECT   highlightRect{ frame_start_x, axT, frame_end_x, axB };
					HBRUSH brHighlight = CreateSolidBrush(RGB(80, 20, 20));
					FillRect(hdc, &highlightRect, brHighlight);
					DeleteObject(brHighlight);
				}

				// Draw faint lines for ALL frames
				for (int i = start_idx; i <= end_idx; ++i)
				{
					double xf = n > 1 ? (double)i / (n - 1) : 0.5;
					double nx = (xf - start_frac) / std::max(1e-9, view_frac);
					if (nx < 0 || nx > 1)
						continue;
					int center_x = g_left + (int)((g_right - g_left) * nx);

					int frame_start_x = std::max(g_left, center_x - frame_px_width / 2);

					// Draw faint vertical line at frame start
					HPEN	penFaint = CreatePen(PS_SOLID, 1, RGB(40, 40, 40));
					HGDIOBJ oldPenFaint = SelectObject(hdc, penFaint);
					MoveToEx(hdc, frame_start_x, axT, NULL);
					LineTo(hdc, frame_start_x, axB);
					SelectObject(hdc, oldPenFaint);
					DeleteObject(penFaint);
				}

				// Set strict clipping region for event labels to prevent overflow
				HRGN clipR_event_labels =
					CreateRectRgn(left_w + g_left, axT - scroll_pos, left_w + g_right, axB - scroll_pos);
				SelectClipRgn(hdc, clipR_event_labels);

				// Draw events with scaled fonts
				// Fixed positions within frame bounds, ordered left to right
				for (int i = start_idx; i <= end_idx; ++i)
				{
					const auto& evs = frames[i].events;
					if (evs.empty())
						continue;

					double xf = n > 1 ? (double)i / (n - 1) : 0.5;
					double nx = (xf - start_frac) / std::max(1e-9, view_frac);
					if (nx < 0 || nx > 1)
						continue;
					int center_x = g_left + (int)((g_right - g_left) * nx);

					// Calculate frame boundaries based on actual frame width
					int frame_left = center_x - frame_px_width / 2;
					int frame_right = frame_left + frame_px_width;

					// Clamp to visible area for display
					int visible_left = std::max(g_left, frame_left);
					int visible_right = std::min(g_right, frame_right);
					int visible_width = visible_right - visible_left;

					// Scale font to fit visible width
					int		 font_size = std::max(8, std::min(14, visible_width / 3));
					LOGFONTA lf{};
					lf.lfHeight = -font_size;
					lf.lfEscapement = 900; // 90 degrees counter-clockwise
					lf.lfOrientation = 900;
					lf.lfWeight = FW_NORMAL;
					lf.lfCharSet = DEFAULT_CHARSET;
					lf.lfQuality = ANTIALIASED_QUALITY;
					strcpy_s(lf.lfFaceName, "Segoe UI");
					HFONT	hRotatedFont = CreateFontIndirectA(&lf);
					HGDIOBJ oldFont = SelectObject(hdc, hRotatedFont);

					// Draw 90-degree rotated text labels with fixed positions
					int	 num_events = (int)evs.size();
					bool can_show_text = (visible_width >= 20); // Minimum width to show text

					if (can_show_text)
					{
						// Draw text labels at fixed positions within frame bounds
						// Positions are relative to frame, not viewport
						int				 available_height = axB - axT - 10; // Available height for text (with margins)
						std::vector<int> used_positions;					// Track used x positions to avoid overlaps

						for (size_t j = 0; j < evs.size(); ++j)
						{
							const auto& e = evs[j];

							int event_color_r = (int)(e.color.x * 255);
							int event_color_g = (int)(e.color.y * 255);
							int event_color_b = (int)(e.color.z * 255);

							SetTextColor(hdc, RGB(event_color_r, event_color_g, event_color_b));
							SetBkMode(hdc, TRANSPARENT);
							std::wstring wname(e.name.begin(), e.name.end());

							// Measure text extent (width when horizontal becomes height when rotated 90°)
							SIZE text_size{};
							GetTextExtentPoint32W(hdc, wname.c_str(), (int)wname.size(), &text_size);
							int text_height_when_rotated = text_size.cx; // Width becomes height when rotated
							int text_width_when_rotated = text_size.cy;	 // Height becomes width when rotated

							// Calculate fixed position within the actual frame bounds
							// Ensure the text (which has width when rotated) stays within the frame
							int x_in_frame;
							if (num_events == 1)
							{
								x_in_frame = frame_left + frame_px_width / 2;
							}
							else
							{
								// Calculate position and constrain to prevent overflow
								// Reserve space for the text width on the right side
								int usable_width = frame_px_width - text_width_when_rotated;
								if (usable_width < 1)
									usable_width = 1;
								x_in_frame = frame_left + (int)(usable_width * j / (num_events - 1));
							}

							// Ensure x_in_frame stays within frame bounds, accounting for text width
							x_in_frame =
								std::max(frame_left, std::min(x_in_frame, frame_right - text_width_when_rotated));

							// Only draw if position is visible
							if (x_in_frame < visible_left || x_in_frame > visible_right)
								continue;

							// Calculate text position, ensuring it stays within bounds
							// Text is rotated 90° CCW, so it extends upward from text_y
							int text_y = axB - 5;

							// Clamp text to stay within the events section
							if (text_height_when_rotated > available_height)
							{
								// Text is too long, draw from top with available space
								text_y = axT + available_height;
							}
							else
							{
								// Ensure text doesn't extend above axT
								if (text_y - text_height_when_rotated < axT)
									text_y = axT + text_height_when_rotated;
							}

							// Check for overlaps with previous labels and adjust x position if needed
							bool overlap = false;
							for (int used_x : used_positions)
							{
								if (std::abs(x_in_frame - used_x) < text_width_when_rotated + 2)
								{
									overlap = true;
									break;
								}
							}

							// If there's overlap, try to shift slightly within frame bounds
							if (overlap && num_events > 1)
							{
								int offset = text_width_when_rotated + 2;
								int new_x = x_in_frame + offset;
								// Ensure new position doesn't overflow frame bounds
								if (new_x + text_width_when_rotated <= frame_right && new_x <= visible_right)
									x_in_frame = new_x;
							}

							used_positions.push_back(x_in_frame);

							TextOutW(hdc, x_in_frame, text_y, wname.c_str(), (int)wname.size());
						}
					}
					else
					{
						// Draw dots only when text cannot be shown, stacked vertically
						int dot_radius = 3;
						int dot_spacing = 8; // Vertical spacing between dots
						int dot_start_y = axT + 5;

						for (size_t j = 0; j < evs.size(); ++j)
						{
							const auto& e = evs[j];
							int			event_color_r = (int)(e.color.x * 255);
							int			event_color_g = (int)(e.color.y * 255);
							int			event_color_b = (int)(e.color.z * 255);

							// Draw dot at frame center, stacked vertically for multiple events
							int dot_x = center_x;
							int dot_y = dot_start_y + (int)j * dot_spacing;

							HBRUSH	brDot = CreateSolidBrush(RGB(event_color_r, event_color_g, event_color_b));
							HGDIOBJ oldBrush = SelectObject(hdc, brDot);
							HPEN	penDot = CreatePen(PS_SOLID, 1, RGB(event_color_r, event_color_g, event_color_b));
							HGDIOBJ oldPenDot = SelectObject(hdc, penDot);
							Ellipse(
								hdc, dot_x - dot_radius, dot_y - dot_radius, dot_x + dot_radius, dot_y + dot_radius);
							SelectObject(hdc, oldPenDot);
							SelectObject(hdc, oldBrush);
							DeleteObject(penDot);
							DeleteObject(brDot);
						}
					}

					SelectObject(hdc, oldFont);
					DeleteObject(hRotatedFont);
				}

				// Restore original clipping region for events section
				DeleteObject(clipR_event_labels);
				SelectClipRgn(hdc, clipR_events);

				SetTextColor(hdc, RGB(255, 255, 255));
				bottom_y += events_h + 50;

				// Restore previous viewport and clip
				SetViewportOrgEx(hdc, oldOrgEv.x, oldOrgEv.y, nullptr);
				DeleteObject(clipR_events);
				SelectClipRgn(hdc, NULL);
			}
			// Phase B1: reopen viewport and draw unpinned numeric + categorical
			SetViewportOrgEx(hdc, left_w, -scroll_pos, &oldOrg);
			clipR = CreateRectRgn(left_w, 0, W - sb_w, H - sb_h);
			SelectClipRgn(hdc, clipR);
			pen = CreatePen(PS_SOLID, 1, RGB(220, 220, 220));
			oldPen = SelectObject(hdc, pen);
			Gdiplus::Graphics gr2(hdc);
			gr2.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
			// Numeric unpinned
			for (const auto& key : numeric_keys)
			{
				if (pinned_keys.count(key) != 0)
					continue;
				if (!keyVisible(key))
					continue;
				const auto& vals = plot_data[key];
				if (vals.empty())
					continue;
				// Get or set custom height for this numeric timeline graph
				int current_graph_h = timeline_numeric_height.count(key) ? timeline_numeric_height[key] : graph_h;
				if (!timeline_numeric_height.count(key)) timeline_numeric_height[key] = current_graph_h;
				// Skip if completely off-screen
				int item_top = bottom_y - scroll_pos;
				int item_bottom = bottom_y + current_graph_h + 50 - scroll_pos;
				if (item_bottom < 0 || item_top > H - sb_h)
				{
					bottom_y += current_graph_h + 50;
					continue;
				}
				double mn = *std::min_element(vals.begin(), vals.end()),
					mx = *std::max_element(vals.begin(), vals.end());
				if (mn == mx)
				{
					mn -= 1;
					mx += 1;
				}
				// Selection overlay (white) aligned to full frame rectangles
				int sel_sx = -1, sel_ex = -1, sel_axT = bottom_y + 30, sel_axB = bottom_y + current_graph_h;
				int frame_px_sel = std::max(1,
					(int)std::round(((double)(g_right - g_left)) / (double)std::max<size_t>(1, (n > 1 ? n - 1 : 1))
						/ std::max(1e-9, view_frac)));
				if (HasSelection())
				{
					size_t sIdx = 0, eIdx = 0;
					GetSelectionRange(sIdx, eIdx);
					double sxf = (n > 1) ? (double)sIdx / (double)(n - 1) : 0.0;
					double exf = (n > 1) ? (double)eIdx / (double)(n - 1) : 0.0;
					double snx = (sxf - start_frac) / view_frac;
					double enx = (exf - start_frac) / view_frac;
					int center_sx = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, snx)));
					int center_ex = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, enx)));
					int left_start = center_sx - frame_px_sel / 2;
					int right_end = center_ex + frame_px_sel / 2;
					if (right_end < left_start)
						std::swap(right_end, left_start);
					left_start = std::max(g_left, left_start);
					right_end = std::min(g_right, right_end);
					sel_sx = left_start;
					sel_ex = right_end;
				}
				int labelX = 5;
				TextOutA(hdc, labelX, bottom_y, key.c_str(), (int)key.size());
				SIZE sz{};
				GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &sz);
				// Pin next to label, value after pin
				const char* pinPinned = "[*]";
				const char* pinUnpinned = "[ ]";
				const char* pinTxt = (pinned_keys.count(key) != 0) ? pinPinned : pinUnpinned;
				SIZE		szPin{};
				GetTextExtentPoint32A(hdc, pinTxt, (int)strlen(pinTxt), &szPin);
				int pinX = labelX + sz.cx + 6;
				TextOutA(hdc, pinX, bottom_y, pinTxt, (int)strlen(pinTxt));
				RECT prc{ left_w + pinX, bottom_y - scroll_pos, left_w + pinX + szPin.cx, bottom_y - scroll_pos + 16 };
				pin_hits.push_back(PinHit{ prc, key });
				std::string valStr;
				SIZE		valSz{};
				if (!vals.empty())
				{
					double			   vcur = vals[std::min(current, vals.size() - 1)];
					std::ostringstream oss;
					oss.setf(std::ios::fixed);
					oss << std::setprecision(3) << "  " << vcur;
					valStr = oss.str();
					COLORREF oldC = GetTextColor(hdc);
					SetTextColor(hdc, RGB(100, 200, 255));
					int valX = pinX + szPin.cx + 6;
					TextOutA(hdc, valX, bottom_y, valStr.c_str(), (int)valStr.size());
					GetTextExtentPoint32A(hdc, valStr.c_str(), (int)valStr.size(), &valSz);
					SetTextColor(hdc, oldC);
				}
				RECT lrc{ left_w + labelX, bottom_y - scroll_pos, left_w + labelX + sz.cx, bottom_y - scroll_pos + 16 };
				label_hits.push_back(LabelHit{ lrc, key, LabelHit::Numeric });
				int axT = bottom_y + 30, axB = bottom_y + current_graph_h;
				// Background fill (timeline background)
				{
					RECT bg{ g_left, axT, g_right, axB };
					HBRUSH br = CreateSolidBrush(RGB(17, 17, 17));
					FillRect(hdc, &bg, br);
					DeleteObject(br);
				}
				// Very faint frame boundary lines if frame width > 1px
				if (frame_px_sel > 1)
				{
					int start_idx = (int)std::floor(start_frac * (n > 1 ? n - 1 : 0));
					int end_idx = (int)std::ceil((start_frac + view_frac) * (n > 1 ? n - 1 : 0));
					start_idx = std::max(0, start_idx);
					end_idx = std::min((int)n - 1, end_idx);
					HPEN penFaint = CreatePen(PS_SOLID, 1, RGB(35, 35, 35));
					HGDIOBJ oldPF = SelectObject(hdc, penFaint);
					for (int i = start_idx; i <= end_idx; ++i)
					{
						double xf = n > 1 ? (double)i / (n - 1) : 0.5;
						double nx = (xf - start_frac) / std::max(1e-9, view_frac);
						if (nx < 0 || nx > 1) continue;
						int center_x = g_left + (int)((g_right - g_left) * nx);
						int frame_start_x = std::max(g_left, center_x - frame_px_sel / 2);
						MoveToEx(hdc, frame_start_x, axT, NULL);
						LineTo(hdc, frame_start_x, axB);
					}
					SelectObject(hdc, oldPF);
					DeleteObject(penFaint);
				}
				// Selection overlay (white) above background, below red indicator & plot lines
				if (HasSelection() && sel_sx >= 0 && sel_ex > sel_sx)
				{
					int saved3 = SaveDC(hdc);
					Gdiplus::Graphics go3(hdc);
					Gdiplus::SolidBrush sbr(Gdiplus::Color(255, 255, 255, 255));
					go3.FillRectangle(&sbr, sel_sx, sel_axT, sel_ex - sel_sx, sel_axB - sel_axT);
					RestoreDC(hdc, saved3);
					SetViewportOrgEx(hdc, left_w, -scroll_pos, nullptr);
					HRGN rgn_restore3 = CreateRectRgn(left_w, 0, W - sb_w, H - sb_h);
					SelectClipRgn(hdc, rgn_restore3);
					DeleteObject(rgn_restore3);
				}
				// Red current frame indicator aligned to frame rectangle
				double curf = n > 1 ? (double)current / (n - 1) : 0.5;
				double ncur = (curf - start_frac) / view_frac;
				if (ncur >= 0 && ncur <= 1)
				{
					int center_cx = g_left + (int)((g_right - g_left) * ncur);
					int frame_px = frame_px_sel;
					int rx0 = center_cx - frame_px / 2;
					int rx1 = rx0 + frame_px;
					rx0 = std::max(g_left, rx0);
					rx1 = std::min(g_right, rx1);
					RECT r{ rx0, axT, rx1, axB };
					HBRUSH hb = CreateSolidBrush(RGB(240, 60, 60));
					FillRect(hdc, &r, hb);
					DeleteObject(hb);
				}
				// Axis lines (under plot lines)
				MoveToEx(hdc, g_left, axB, NULL);
				LineTo(hdc, g_right, axB);
				MoveToEx(hdc, g_left, axT, NULL);
				LineTo(hdc, g_left, axB);
				HPEN penDefault = CreatePen(PS_SOLID, 1, RGB(220, 220, 220));
				HPEN penBlack = CreatePen(PS_SOLID, 1, RGB(0, 0, 0));
				size_t i = 0;
				while (i < vals.size())
				{
					// Find the end of the segment where value stays the same
					size_t i_end = i;
					while (i_end + 1 < vals.size() && vals[i_end + 1] == vals[i])
						++i_end;

					// Draw horizontal line from i to i_end (optimized segment)
					double xf0 = n > 1 ? (double)i / (n - 1) : 0.5;
					double xf1 = n > 1 ? (double)i_end / (n - 1) : 0.5;
					double nx0 = (xf0 - start_frac) / view_frac;
					double nx1 = (xf1 - start_frac) / view_frac;

					if (!(nx1 < 0 || nx0 > 1))
					{
						int	   x0 = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx0)));
						int	   x1 = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx1)));
						double yf0 = (vals[i] - mn) / (mx - mn);
						int	   y0 = axB - (int)((axB - axT) * yf0);
						double yf1 = (vals[i_end] - mn) / (mx - mn);
						int	   y1 = axB - (int)((axB - axT) * yf1);
						bool inSel0 = HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x0 >= sel_sx && x0 <= sel_ex;
						bool inSel1 = HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x1 >= sel_sx && x1 <= sel_ex;
						HGDIOBJ oldPenSeg = SelectObject(hdc, (inSel0 && inSel1) ? penBlack : penDefault);
						MoveToEx(hdc, x0, y0, NULL);
						LineTo(hdc, x1, y1);
						SelectObject(hdc, oldPenSeg);
					}

					// Draw connecting line to next segment if it exists
					if (i_end + 1 < vals.size())
					{
						double xf_end = n > 1 ? (double)i_end / (n - 1) : 0.5;
						double xf_next = n > 1 ? (double)(i_end + 1) / (n - 1) : 0.5;
						double nx_end = (xf_end - start_frac) / view_frac;
						double nx_next = (xf_next - start_frac) / view_frac;

						if (!(nx_next < 0 || nx_end > 1))
						{
							int	   x_end = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx_end)));
							int	   x_next = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx_next)));
							double yf_end = (vals[i_end] - mn) / (mx - mn);
							int	   y_end = axB - (int)((axB - axT) * yf_end);
							double yf_next = (vals[i_end + 1] - mn) / (mx - mn);
							int	   y_next = axB - (int)((axB - axT) * yf_next);
							bool   inSel_end =
								HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x_end >= sel_sx && x_end <= sel_ex;
							bool inSel_next = HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x_next >= sel_sx
								&& x_next <= sel_ex;
							HGDIOBJ oldPenConn = SelectObject(hdc, (inSel_end && inSel_next) ? penBlack : penDefault);
							MoveToEx(hdc, x_end, y_end, NULL);
							LineTo(hdc, x_next, y_next);
							SelectObject(hdc, oldPenConn);
						}
					}

					i = i_end + 1;
				}
				DeleteObject(penDefault);
				DeleteObject(penBlack);
				// Edge range labels
				std::ostringstream mnS;
				mnS.setf(std::ios::fixed);
				mnS << std::setprecision(2) << mn;
				std::ostringstream mxS;
				mxS.setf(std::ios::fixed);
				mxS << std::setprecision(2) << mx;
				std::string smn = mnS.str(), smx = mxS.str();
				TextOutA(hdc, g_left + 2, axB - 14, smn.c_str(), (int)smn.size());
				TextOutA(hdc, g_left + 2, axT, smx.c_str(), (int)smx.size());
				std::ostringstream leftIdx;
				leftIdx << (int)std::floor(start_frac * (n > 1 ? n - 1 : 0));
				std::ostringstream rightIdx;
				rightIdx << (int)std::ceil((start_frac + view_frac) * (n > 1 ? n - 1 : 0));
				std::string sL = leftIdx.str(), sR = rightIdx.str();
				TextOutA(hdc, g_left, axB + 2, sL.c_str(), (int)sL.size());
				SIZE sRSZ{};
				GetTextExtentPoint32A(hdc, sR.c_str(), (int)sR.size(), &sRSZ);
				TextOutA(hdc, g_right - sRSZ.cx, axB + 2, sR.c_str(), (int)sR.size());
				// Add resize hit strip at bottom edge (unpinned numeric timeline graph)
				{
					RECT rsz{ left_w + g_left, axB - 4 - scroll_pos, left_w + g_right, axB - scroll_pos };
					resize_hits.push_back(ResizeHit{ rsz, key, false, false, true, false });
				}
				bottom_y += current_graph_h + 50; // extra spacing to avoid overlap and keep labels clear
			}
			// Categorical unpinned
			for (const auto& key : cat_keys)
			{
				if (pinned_keys.count(key) != 0)
					continue;
				if (!keyVisible(key))
					continue;
				const auto& vals = cat_data[key];
				if (vals.empty())
					continue;
				// Get or set custom height for this categorical timeline graph
				int current_graph_h_cat = timeline_categorical_height.count(key) ? timeline_categorical_height[key] : graph_h;
				if (!timeline_categorical_height.count(key)) timeline_categorical_height[key] = current_graph_h_cat;
				// Skip if completely off-screen
				int item_top = bottom_y - scroll_pos;
				int item_bottom = bottom_y + current_graph_h_cat + 50 - scroll_pos;
				if (item_bottom < 0 || item_top > H - sb_h)
				{
					bottom_y += current_graph_h_cat + 50;
					continue;
				}
				int axT = bottom_y + 20, axB = bottom_y + current_graph_h_cat;
				// Background (timeline background)
				{
					RECT bg{ g_left, axT, g_right, axB };
					HBRUSH br = CreateSolidBrush(RGB(17, 17, 17));
					FillRect(hdc, &bg, br);
					DeleteObject(br);
				}
				// Compute frame pixel width then faint frame boundary lines (unpinned categorical)
				int frame_px_cat = std::max(1,
					(int)std::round(((double)(g_right - g_left)) / (double)std::max<size_t>(1, (n > 1 ? n - 1 : 1))
						/ std::max(1e-9, view_frac)));
				if (frame_px_cat > 1)
				{
					int start_idx = (int)std::floor(start_frac * (n > 1 ? n - 1 : 0));
					int end_idx = (int)std::ceil((start_frac + view_frac) * (n > 1 ? n - 1 : 0));
					start_idx = std::max(0, start_idx);
					end_idx = std::min((int)n - 1, end_idx);
					HPEN penFaint = CreatePen(PS_SOLID, 1, RGB(35, 35, 35));
					HGDIOBJ oldPF = SelectObject(hdc, penFaint);
					for (int i = start_idx; i <= end_idx; ++i)
					{
						double xf = n > 1 ? (double)i / (n - 1) : 0.5;
						double nx = (xf - start_frac) / std::max(1e-9, view_frac);
						if (nx < 0 || nx > 1) continue;
						int center_x = g_left + (int)((g_right - g_left) * nx);
						int frame_start_x = std::max(g_left, center_x - frame_px_cat / 2);
						MoveToEx(hdc, frame_start_x, axT, NULL);
						LineTo(hdc, frame_start_x, axB);
					}
					SelectObject(hdc, oldPF);
					DeleteObject(penFaint);
				}
				// Selection overlay (white) above background aligned to frame rectangles
				int sel_sx = -1, sel_ex = -1;
				if (HasSelection())
				{
					size_t sIdx = 0, eIdx = 0;
					GetSelectionRange(sIdx, eIdx);
					double sxf = (n > 1) ? (double)sIdx / (double)(n - 1) : 0.0;
					double exf = (n > 1) ? (double)eIdx / (double)(n - 1) : 0.0;
					double snx = (sxf - start_frac) / view_frac;
					double enx = (exf - start_frac) / view_frac;
					int center_sx = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, snx)));
					int center_ex = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, enx)));
					int left_start = center_sx - frame_px_cat / 2;
					int right_end = center_ex + frame_px_cat / 2;
					if (right_end < left_start)
						std::swap(right_end, left_start);
					left_start = std::max(g_left, left_start);
					right_end = std::min(g_right, right_end);
					sel_sx = left_start;
					sel_ex = right_end;
					int saved4 = SaveDC(hdc);
					Gdiplus::Graphics go4(hdc);
					Gdiplus::SolidBrush sbr(Gdiplus::Color(255, 255, 255, 255));
					go4.FillRectangle(&sbr, sel_sx, axT, sel_ex - sel_sx, axB - axT);
					RestoreDC(hdc, saved4);
					SetViewportOrgEx(hdc, left_w, -scroll_pos, nullptr);
					HRGN rgn_restore4 = CreateRectRgn(left_w, 0, W - sb_w, H - sb_h);
					SelectClipRgn(hdc, rgn_restore4);
					DeleteObject(rgn_restore4);
				}
				// Red current frame indicator aligned to frame rectangle
				double curf_cat_u = n > 1 ? (double)current / (n - 1) : 0.5;
				double ncur_cat_u = (curf_cat_u - start_frac) / view_frac;
				if (ncur_cat_u >= 0 && ncur_cat_u <= 1)
				{
					int center_cx = g_left + (int)((g_right - g_left) * ncur_cat_u);
					int frame_px = frame_px_cat;
					int rx0 = center_cx - frame_px / 2;
					int rx1 = rx0 + frame_px;
					rx0 = std::max(g_left, rx0);
					rx1 = std::min(g_right, rx1);
					RECT r{ rx0, axT, rx1, axB };
					HBRUSH hb = CreateSolidBrush(RGB(240, 60, 60));
					FillRect(hdc, &r, hb);
					DeleteObject(hb);
				}
				// Axis baseline (plot layer)
				MoveToEx(hdc, g_left, axB, NULL);
				LineTo(hdc, g_right, axB);
				int labelX = 5;
				TextOutA(hdc, labelX, bottom_y, key.c_str(), (int)key.size());
				SIZE szK{};
				GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szK);
				const char* pinPinnedCat = "[*]";
				const char* pinUnpinnedCat = "[ ]";
				const char* pinTxtCat = (pinned_keys.count(key) != 0) ? pinPinnedCat : pinUnpinnedCat;
				SIZE		szPinCat{};
				GetTextExtentPoint32A(hdc, pinTxtCat, (int)strlen(pinTxtCat), &szPinCat);
				int pinX = labelX + szK.cx + 6;
				TextOutA(hdc, pinX, bottom_y, pinTxtCat, (int)strlen(pinTxtCat));
				RECT prc{ left_w + pinX, bottom_y - scroll_pos, left_w + pinX + szPinCat.cx,
					bottom_y - scroll_pos + 16 };
				pin_hits.push_back(PinHit{ prc, key });
				std::map<std::string, int> idx;
				std::vector<std::string>   levels;
				for (auto& v : vals)
					if (!idx.count(v))
					{
						idx[v] = (int)levels.size();
						levels.push_back(v);
					}
				int	   L = std::max(1, (int)levels.size());
				double step = (axB - axT) / (double)L;
				int	   curIdx = -1;
				if (!vals.empty())
				{
					auto it = idx.find(vals[std::min(current, vals.size() - 1)]);
					if (it != idx.end())
						curIdx = it->second;
				}
				for (int i = 0; i < L; ++i)
				{
					int		 y = axT + (int)((i + 0.5) * step);
					COLORREF oldC = GetTextColor(hdc);
					if (i == curIdx)
						SetTextColor(hdc, RGB(100, 200, 255));
					TextOutA(hdc, g_left + 2, y - 8, levels[i].c_str(), (int)levels[i].size());
					SetTextColor(hdc, oldC);
				}
				RECT lrc{ left_w + labelX, bottom_y - scroll_pos, left_w + labelX + szK.cx,
					bottom_y - scroll_pos + 16 };
				label_hits.push_back(LabelHit{ lrc, key, LabelHit::Categorical });
				auto y_for = [&](const std::string& v) {
					int id = idx.count(v) ? idx[v] : 0;
					return axT + (int)((id + 0.5) * step);
					};
				HPEN penDefaultCat = CreatePen(PS_SOLID, 1, RGB(220, 220, 220));
				HPEN penBlackCat = CreatePen(PS_SOLID, 1, RGB(0, 0, 0));
				for (size_t i = 0; i + 1 < vals.size(); ++i)
				{
					double xf0 = n > 1 ? (double)i / (n - 1) : 0.5;
					double xf1 = n > 1 ? (double)(i + 1) / (n - 1) : 0.5;
					double nx0 = (xf0 - start_frac) / view_frac;
					double nx1 = (xf1 - start_frac) / view_frac;
					if (nx1 < 0 || nx0 > 1)
						continue;
					int		x0 = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx0)));
					int		x1 = g_left + (int)((g_right - g_left) * std::max(0.0, std::min(1.0, nx1)));
					int		y0 = y_for(vals[i]);
					int		y1 = y_for(vals[i + 1]);
					bool	inSel0 = HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x0 >= sel_sx && x0 <= sel_ex;
					bool	inSel1 = HasSelection() && sel_sx >= 0 && sel_ex > sel_sx && x1 >= sel_sx && x1 <= sel_ex;
					HGDIOBJ oldPenSeg = SelectObject(hdc, (inSel0 && inSel1) ? penBlackCat : penDefaultCat);
					MoveToEx(hdc, x0, y0, NULL);
					LineTo(hdc, x1, y0);
					if (y1 != y0 && nx1 >= 0 && nx1 <= 1)
					{
						MoveToEx(hdc, x1, y0, NULL);
						LineTo(hdc, x1, y1);
					}
					SelectObject(hdc, oldPenSeg);
				}
				DeleteObject(penDefaultCat);
				DeleteObject(penBlackCat);
				// Add resize hit strip at bottom edge (unpinned categorical timeline graph)
				{
					RECT rsz{ left_w + g_left, axB - 4 - scroll_pos, left_w + g_right, axB - scroll_pos };
					resize_hits.push_back(ResizeHit{ rsz, key, false, false, false, true });
				}
				bottom_y += current_graph_h_cat + 40;
			}
			// Tear down viewport again
			SelectObject(hdc, oldPen);
			DeleteObject(pen);
			SetViewportOrgEx(hdc, oldOrg.x, oldOrg.y, nullptr);
			DeleteObject(clipR);
			SelectClipRgn(hdc, NULL);
			// Phase B2: 2D/3D unpinned
			for (const auto& key : p2_keys)
			{
				if (pinned_keys.count(key) != 0)
					continue;
				auto& vec = point2d_data[key];
				int	  ph = panel2d_height.count(key) ? panel2d_height[key] : (graph_h * 2);
				if (!panel2d_height.count(key)) panel2d_height[key] = ph;
				int	  size = std::min(g_right - g_left, ph - 20);
				int	  margin = 10;
				int	  cx = g_left + (g_right - g_left - size) / 2;
				int	  cy = bottom_y + 20 + (ph - 20 - size) / 2;
				if ((pinned_keys.count(key) == 0) && !search_filter.empty())
				{
					std::string low;
					low.reserve(key.size());
					for (char c : key)
						low.push_back((char)tolower((unsigned char)c));
					if (low.find(search_filter) == std::string::npos)
					{
						bottom_y += ph + 30;
						continue;
					}
				}
				// Skip if completely off-screen
				int item_top = bottom_y - scroll_pos;
				int item_bottom = bottom_y + ph + 40 - scroll_pos;
				if (item_bottom < 0 || item_top > H - sb_h)
				{
					bottom_y += ph + 40;
					continue;
				}
				HGDIOBJ oldBr = SelectObject(hdc, GetStockObject(NULL_BRUSH));
				HPEN	axP = CreatePen(PS_SOLID, 1, RGB(200, 200, 200));
				HGDIOBJ op = SelectObject(hdc, axP);
				// Background fill for 2D panel (unpinned)
				{
					RECT   panel{ left_w + cx, cy - scroll_pos, left_w + cx + size, cy + size - scroll_pos };
					HBRUSH br = CreateSolidBrush(RGB(17, 17, 17));
					FillRect(hdc, &panel, br);
					DeleteObject(br);
				}
				// Resize strip for unpinned 2D
				{
					RECT rsz{ left_w + cx, cy + size - scroll_pos - 4, left_w + cx + size, cy + size - scroll_pos };
					resize_hits.push_back(ResizeHit{ rsz, key, false, false });
				}
				// Spatial panel hit area for unpinned 2D
				{
					int axL = left_w + cx + margin, axT = cy - scroll_pos + margin;
					int drawableSize = size - 2 * margin;
					RECT spatialRc{ axL, axT, axL + drawableSize, axT + drawableSize };
					spatial_hits.push_back(SpatialHit{ spatialRc, key, false, size, margin });
				}
				Rectangle(hdc, left_w + cx, cy - scroll_pos, left_w + cx + size, cy + size - scroll_pos);
				int axL = left_w + cx + margin, axR = left_w + cx + size - margin, axT = cy - scroll_pos + margin,
					axB = cy - scroll_pos + size - margin;
				MoveToEx(hdc, axL, axB, NULL);
				LineTo(hdc, axR, axB);
				MoveToEx(hdc, axL, axB, NULL);
				LineTo(hdc, axL, axT);
				SelectObject(hdc, op);
				DeleteObject(axP);
				SelectObject(hdc, oldBr);
				int labelX2 = 5;
				TextOutA(hdc, left_w + labelX2, bottom_y - scroll_pos, key.c_str(), (int)key.size());
				SIZE szk{};
				GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szk);
				const char* pinPinned2D = "[*]";
				const char* pinUnpinned2D = "[ ]";
				const char* pinTxt2D = (pinned_keys.count(key) != 0) ? pinPinned2D : pinUnpinned2D;
				SIZE		szPin2D{};
				GetTextExtentPoint32A(hdc, pinTxt2D, (int)strlen(pinTxt2D), &szPin2D);
				int pinX2D_abs = left_w + labelX2 + szk.cx + 6;
				TextOutA(hdc, pinX2D_abs, bottom_y - scroll_pos, pinTxt2D, (int)strlen(pinTxt2D));
				RECT prc2D{ pinX2D_abs, bottom_y - scroll_pos, pinX2D_abs + szPin2D.cx, bottom_y - scroll_pos + 16 };
				pin_hits.push_back(PinHit{ prc2D, key });
				if (!vec.empty())
				{
					const auto& pcur = vec[std::min(current, vec.size() - 1)];
					std::ostringstream oss;
					oss.setf(std::ios::fixed);
					oss << std::setprecision(3) << "  (" << pcur.x << ", " << pcur.y << ")";
					auto	 s = oss.str();
					COLORREF oldC = GetTextColor(hdc);
					SetTextColor(hdc, RGB(100, 200, 255));
					int valX = pinX2D_abs + szPin2D.cx + 6;
					TextOutA(hdc, valX, bottom_y - scroll_pos, s.c_str(), (int)s.size());
					SetTextColor(hdc, oldC);
				}
				if (!vec.empty())
				{
					auto rf = range2d[key];
					auto pcur = vec[std::min(current, vec.size() - 1)];
					auto& ctr = panel2d_center[key];
					if (panel2d_center.find(key) == panel2d_center.end()) ctr = Vec2f{ pcur.x, pcur.y };
					auto make_window = [&](float center, float fmin, float fmax) {
						float w = (fmax - fmin) / (float)std::max(1.0, spatial_zoom);
						if (w < 1e-4f)
							w = 1e-4f;
						float mn = center - w * 0.5f;
						float mx = center + w * 0.5f;
						if (mn < fmin)
						{
							mn = fmin;
							mx = mn + w;
						}
						if (mx > fmax)
						{
							mx = fmax;
							mn = mx - w;
						}
						return std::pair<float, float>(mn, mx);
						};
					auto		   wx = make_window(ctr.x, rf.minx, rf.maxx);
					auto		   wy = make_window(ctr.y, rf.miny, rf.maxy);
					std::ostringstream xminS;
					xminS.setf(std::ios::fixed);
					xminS << std::setprecision(2) << wx.first;
					std::ostringstream xmaxS;
					xmaxS.setf(std::ios::fixed);
					xmaxS << std::setprecision(2) << wx.second;
					std::string sxmin = xminS.str(), sxmax = xmaxS.str();
					int			leftEdge = left_w + cx;
					int			rightEdge = left_w + cx + size;
					int			topEdge = cy - scroll_pos;
					int			bottomEdge = cy + size - scroll_pos;
					SIZE		sxmaxSz{};
					GetTextExtentPoint32A(hdc, sxmax.c_str(), (int)sxmax.size(), &sxmaxSz);
					TextOutA(hdc, leftEdge + margin, bottomEdge + 2, sxmin.c_str(), (int)sxmin.size());
					TextOutA(hdc, rightEdge - margin - sxmaxSz.cx, bottomEdge + 2, sxmax.c_str(), (int)sxmax.size());
					std::ostringstream yminS;
					yminS.setf(std::ios::fixed);
					yminS << std::setprecision(2) << wy.first;
					std::ostringstream ymaxS;
					ymaxS.setf(std::ios::fixed);
					ymaxS << std::setprecision(2) << wy.second;
					std::string symin = yminS.str(), symax = ymaxS.str();
					SIZE		symaxSz{};
					GetTextExtentPoint32A(hdc, symax.c_str(), (int)symax.size(), &symaxSz);
					TextOutA(hdc, leftEdge + margin, topEdge - 16, symax.c_str(), (int)symax.size());
					TextOutA(hdc, leftEdge + margin + 80, bottomEdge + 2, symin.c_str(), (int)symin.size());
					RECT lrc{ left_w + labelX2, bottom_y - scroll_pos, left_w + labelX2 + szk.cx,
						bottom_y - scroll_pos + 16 };
					label_hits.push_back(LabelHit{ lrc, key, LabelHit::Point2D });
					Gdiplus::Graphics g(hdc);
					g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
					size_t npts = vec.size(), c = current;
					size_t start = (c > 50 ? c - 50 : 0);
					size_t end = std::min(npts - 1, c + 50);
					size_t span = (end >= start ? (end - start) : 0);
					std::vector<Gdiplus::PointF> linePts; linePts.reserve(end - start + 1);
					for (size_t i = start; i <= end; ++i)
					{
						const auto& p = vec[i];
						if (p.x < wx.first || p.x > wx.second || p.y < wy.first || p.y > wy.second)
							continue;
						float nx = (p.x - wx.first) / std::max(0.0001f, (wx.second - wx.first));
						float ny = (p.y - wy.first) / std::max(0.0001f, (wy.second - wy.first));
						int px = cx + margin + (int)((size - 2 * margin) * nx);
						int py = cy + (size - margin) - (int)((size - 2 * margin) * ny);
						linePts.emplace_back((Gdiplus::REAL)(left_w + px), (Gdiplus::REAL)(py - scroll_pos));
					}
					if (linePts.size() >= 2)
					{
						Gdiplus::Pen penLines(Gdiplus::Color(120, 140, 140, 140), 1.0f);
						for (size_t i = 1; i < linePts.size(); ++i)
							g.DrawLine(&penLines, linePts[i - 1], linePts[i]);
					}
					for (size_t i = start; i <= end; ++i)
					{
						const auto& p = vec[i];
						if (p.x < wx.first || p.x > wx.second || p.y < wy.first || p.y > wy.second)
							continue;
						float nx = (p.x - wx.first) / std::max(0.0001f, (wx.second - wx.first));
						float ny = (p.y - wy.first) / std::max(0.0001f, (wy.second - wy.first));
						int px = cx + margin + (int)((size - 2 * margin) * nx);
						int py = cy + (size - margin) - (int)((size - 2 * margin) * ny);
						size_t dist = (i > c ? i - c : c - i);
						double normDist = (span > 0) ? (double)dist / (double)span : 0.0;
						int alpha = (i == c) ? 255 : (int)(40 + 215.0 * std::max(0.0, 1.0 - normDist));
						alpha = std::clamp(alpha, 20, 255);
						if (i == c)
						{
							Gdiplus::SolidBrush cur(Gdiplus::Color(255, 240, 60, 60));
							g.FillEllipse(&cur, (Gdiplus::REAL)(left_w + px - 5), (Gdiplus::REAL)(py - scroll_pos - 5), 10.0f, 10.0f);
						}
						else
						{
							Gdiplus::SolidBrush hist(Gdiplus::Color(alpha, 180, 180, 180));
							g.FillEllipse(&hist, (Gdiplus::REAL)(left_w + px - 2), (Gdiplus::REAL)(py - scroll_pos - 2), 4.0f, 4.0f);
						}
					}
				}
				bottom_y += ph + 40;
			}
			for (const auto& key : p3_keys)
			{
				if (pinned_keys.count(key) != 0)
					continue;
				auto& vec = point3d_data[key];
				int	  ph = panel3d_height.count(key) ? panel3d_height[key] : (graph_h * 2);
				if (!panel3d_height.count(key)) panel3d_height[key] = ph;
				int	  size = std::min(g_right - g_left, ph - 20);
				int	  margin = 10;
				int	  cx = g_left + (g_right - g_left - size) / 2;
				int	  cy = bottom_y + 20 + (ph - 20 - size) / 2;
				if ((pinned_keys.count(key) == 0) && !search_filter.empty())
				{
					std::string low;
					low.reserve(key.size());
					for (char c : key)
						low.push_back((char)tolower((unsigned char)c));
					if (low.find(search_filter) == std::string::npos)
					{
						bottom_y += ph + 30;
						continue;
					}
				}
				// Skip if completely off-screen
				int item_top = bottom_y - scroll_pos;
				int item_bottom = bottom_y + ph + 30 - scroll_pos;
				if (item_bottom < 0 || item_top > H - sb_h)
				{
					bottom_y += ph + 30;
					continue;
				}
				HGDIOBJ oldBr = SelectObject(hdc, GetStockObject(NULL_BRUSH));
				HPEN	boxP = CreatePen(PS_SOLID, 1, RGB(70, 70, 70));
				HGDIOBJ op = SelectObject(hdc, boxP);
				// Background fill for 3D panel (unpinned)
				{
					RECT   panel{ left_w + cx, cy - scroll_pos, left_w + cx + size, cy + size - scroll_pos };
					HBRUSH br = CreateSolidBrush(RGB(17, 17, 17));
					FillRect(hdc, &panel, br);
					DeleteObject(br);
				}
				// Resize strip for unpinned 3D
				{
					RECT rsz{ left_w + cx, cy + size - scroll_pos - 4, left_w + cx + size, cy + size - scroll_pos };
					resize_hits.push_back(ResizeHit{ rsz, key, true, false });
				}
				// Spatial panel hit area for unpinned 3D
				{
					int axL = left_w + cx + margin, axT = cy - scroll_pos + margin;
					int drawableSize = size - 2 * margin;
					RECT spatialRc{ axL, axT, axL + drawableSize, axT + drawableSize };
					spatial_hits.push_back(SpatialHit{ spatialRc, key, true, size, margin });
				}
				Rectangle(hdc, left_w + cx, cy - scroll_pos, left_w + cx + size, cy + size - scroll_pos);
				auto mapIso = [&](float xn, float yn, float zn, int& ox, int& oy) {
					double x = xn - 0.5, y = yn - 0.5, z = zn - 0.5;
					qRotateVec(view_q, x, y, z);
					float px, py;
					project_iso((float)(x + 0.5), (float)(y + 0.5), (float)(z + 0.5), px, py);
					ox = left_w + cx + margin + (int)((size - 2 * margin) * px);
					oy = cy - scroll_pos + margin + (int)((size - 2 * margin) * py);
					};
				std::string base3d = key + " (3D)";
				int			labelX3 = 5;
				// Draw base label in the same coordinate space as other right-pane labels
				TextOutA(hdc, left_w + labelX3, bottom_y - scroll_pos, base3d.c_str(), (int)base3d.size());
				SIZE szk{};
				GetTextExtentPoint32A(hdc, base3d.c_str(), (int)base3d.size(), &szk);
				const char* pinPinned3D = "[*]";
				const char* pinUnpinned3D = "[ ]";
				const char* pinTxt3 = (pinned_keys.count(key) != 0) ? pinPinned3D : pinUnpinned3D;
				SIZE		szPin3{};
				GetTextExtentPoint32A(hdc, pinTxt3, (int)strlen(pinTxt3), &szPin3);
				int pinX3_abs = labelX3 + szk.cx + 6;
				int pinDrawX = left_w + pinX3_abs;
				TextOutA(hdc, pinDrawX, bottom_y - scroll_pos, pinTxt3, (int)strlen(pinTxt3));
				RECT prc3{ pinDrawX, bottom_y - scroll_pos, pinDrawX + szPin3.cx, bottom_y - scroll_pos + 16 };
				pin_hits.push_back(PinHit{ prc3, key });
				if (!vec.empty())
				{
					const auto& pcur = vec[std::min(current, vec.size() - 1)];
					std::ostringstream oss;
					oss.setf(std::ios::fixed);
					oss << std::setprecision(3) << "  (" << pcur.x << ", " << pcur.y << ", " << pcur.z << ")";
					auto	 s = oss.str();
					COLORREF oldC = GetTextColor(hdc);
					SetTextColor(hdc, RGB(100, 200, 255));
					int valX = pinDrawX + szPin3.cx + 8;
					TextOutA(hdc, valX, bottom_y - scroll_pos, s.c_str(), (int)s.size());
					SetTextColor(hdc, oldC);
				}
				if (!vec.empty())
				{
					auto rf = range3d[key];
					auto& ctr3 = panel3d_center[key];
					if (panel3d_center.find(key) == panel3d_center.end())
					{
						const auto& defp = vec[std::min(current, vec.size() - 1)];
						ctr3 = Vec3f_offset{ defp.x, defp.y, defp.z };
					}
					auto make_window = [&](float center, float fmin, float fmax) {
						float w = (fmax - fmin) / (float)std::max(1.0, spatial_zoom);
						if (w < 1e-4f)
							w = 1e-4f;
						float mn = center - w * 0.5f;
						float mx = center + w * 0.5f;
						if (mn < fmin)
						{
							mn = fmin;
							mx = mn + w;
						}
						if (mx > fmax)
						{
							mx = fmax;
							mn = mx - w;
						}
						return std::pair<float, float>(mn, mx);
						};
					size_t		   cidx = current;
					const auto& p0 = vec[cidx];
					auto		   wx = make_window(ctr3.x, rf.minx, rf.maxx);
					auto		   wy = make_window(ctr3.y, rf.miny, rf.maxy);
					auto		   wz = make_window(ctr3.z, rf.minz, rf.maxz);
					std::ostringstream minsLine;
					minsLine.setf(std::ios::fixed);
					minsLine << std::setprecision(2) << "min(" << wx.first << "," << wy.first << "," << wz.first << ")";
					std::ostringstream maxsLine;
					maxsLine.setf(std::ios::fixed);
					maxsLine << std::setprecision(2) << "max(" << wx.second << "," << wy.second << "," << wz.second
						<< ")";
					int topEdge = cy;
					int bottomEdge = cy + size;
					int leftEdge = cx;
					TextOutA(
						hdc, leftEdge + margin, bottomEdge + 2, minsLine.str().c_str(), (int)minsLine.str().size());
					TextOutA(hdc, leftEdge + margin, topEdge - 16, maxsLine.str().c_str(), (int)maxsLine.str().size());
					SIZE szkRange{};
					GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szkRange);
					RECT lrc{ left_w + labelX3, bottom_y - scroll_pos, left_w + labelX3 + szkRange.cx,
						bottom_y - scroll_pos + 16 }; // client coords
					label_hits.push_back(LabelHit{ lrc, key, LabelHit::Point3D });
					auto norm = [&](float v, const std::pair<float, float>& w) {
						return (v - w.first) / std::max(0.0001f, (w.second - w.first));
						};
					auto  clamp01 = [&](float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); };
					float nx0 = clamp01(norm(p0.x, wx));
					float ny0 = clamp01(norm(p0.y, wy));
					float nz0 = clamp01(norm(p0.z, wz));
					int	  bx, by;
					mapIso(nx0, ny0, nz0, bx, by);
					Gdiplus::Graphics g(hdc);
					g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
					size_t npts = vec.size(), c = current;
					size_t start = (c > 50 ? c - 50 : 0);
					size_t end = std::min(npts - 1, c + 50);
					size_t span = (end >= start ? (end - start) : 0);
					Gdiplus::Pen penLines3(Gdiplus::Color(120, 140, 140, 140), 1.0f);
					bool hasPrev3 = false;
					Gdiplus::PointF prevPt3;
					for (size_t i = start; i <= end; ++i)
					{
						const auto& p = vec[i];
						if (p.x < wx.first || p.x > wx.second || p.y < wy.first || p.y > wy.second || p.z < wz.first || p.z > wz.second)
						{
							hasPrev3 = false;
							continue;
						}
						float nx = clamp01(norm(p.x, wx));
						float ny = clamp01(norm(p.y, wy));
						float nz = clamp01(norm(p.z, wz));
						int ix, iy2; mapIso(nx, ny, nz, ix, iy2);
						Gdiplus::PointF currPt3((Gdiplus::REAL)ix, (Gdiplus::REAL)iy2);
						if (hasPrev3)
							g.DrawLine(&penLines3, prevPt3, currPt3);
						prevPt3 = currPt3;
						hasPrev3 = true;
					}
					for (size_t i = start; i <= end; ++i)
					{
						const auto& p = vec[i];
						if (p.x < wx.first || p.x > wx.second || p.y < wy.first || p.y > wy.second || p.z < wz.first || p.z > wz.second)
							continue;
						float nx = clamp01(norm(p.x, wx));
						float ny = clamp01(norm(p.y, wy));
						float nz = clamp01(norm(p.z, wz));
						int ix, iy2; mapIso(nx, ny, nz, ix, iy2);
						size_t dist = (i > c ? i - c : c - i);
						double fadeFactor = std::max(0.0, 1.0 - (double)dist / 20.0);
						int alpha = (i == c) ? 255 : (int)(20 + 235.0 * fadeFactor);
						alpha = std::clamp(alpha, 20, 255);
						if (i == c)
						{
							Gdiplus::SolidBrush cur(Gdiplus::Color(255, 240, 60, 60));
							g.FillEllipse(&cur, (Gdiplus::REAL)(ix - 5), (Gdiplus::REAL)(iy2 - 5), 10.0f, 10.0f);
						}
						else
						{
							Gdiplus::SolidBrush hist(Gdiplus::Color(alpha, 180, 180, 180));
							g.FillEllipse(&hist, (Gdiplus::REAL)(ix - 2), (Gdiplus::REAL)(iy2 - 2), 4.0f, 4.0f);
						}
					}
					auto tfIt = transform3d_data.find(key);
					if (tfIt != transform3d_data.end() && cidx < tfIt->second.size())
					{
						const Transform3D& T = tfIt->second[cidx];
						Vec3f			   Xb, Yb, Zb;
						eulerToBasis(T.rot_deg, Xb, Yb, Zb);
						float wxw = wx.second - wx.first, wyw = wy.second - wy.first, wzw = wz.second - wz.first;
						float wmax = std::max(wxw, std::max(wyw, wzw));
						if (wmax <= 0.0001f)
							wmax = 1.0f;
						float len = 0.15f * wmax;
						Vec3f pend{ T.pos.x + Xb.x * len, T.pos.y + Xb.y * len, T.pos.z + Xb.z * len };
						auto  sn = [&](float v, const std::pair<float, float>& w) {
							return clamp01((v - w.first) / std::max(0.0001f, (w.second - w.first)));
							};
						int sx0, sy0, sx1, sy1;
						mapIso(sn(T.pos.x, wx), sn(T.pos.y, wy), sn(T.pos.z, wz), sx0, sy0);
						mapIso(sn(pend.x, wx), sn(pend.y, wy), sn(pend.z, wz), sx1, sy1);
						HPEN	par = CreatePen(PS_SOLID, 3, RGB(255, 200, 0));
						HGDIOBJ opar = SelectObject(hdc, par);
						MoveToEx(hdc, sx0, sy0, NULL);
						LineTo(hdc, sx1, sy1);
						double dx = (double)(sx1 - sx0), dy = (double)(sy1 - sy0);
						double Ls = std::sqrt(dx * dx + dy * dy);
						if (Ls > 0.001)
						{
							double ux = dx / Ls, uy = dy / Ls;
							double ah = 10.0, aw = 6.0;
							auto   head = [&](double sgn) {
								int hx = (int)(sx1 - ux * ah - uy * aw * sgn);
								int hy = (int)(sy1 - uy * ah + ux * aw * sgn);
								MoveToEx(hdc, sx1, sy1, NULL);
								LineTo(hdc, hx, hy);
								};
							head(+1.0);
							head(-1.0);
						}
						SelectObject(hdc, opar);
						DeleteObject(par);
					}
					int	 gizSize = 42;
					int	 gizMargin = 12;
					int	 gizOX = left_w + cx + gizMargin + 6;
					int	 gizOY = cy + size - gizSize - gizMargin - scroll_pos - 6;
					auto drawGizmo = [&]() {
						double vx[3] = { 1, 0, 0 }, vy[3] = { 0, 1, 0 }, vz[3] = { 0, 0, 1 };
						qRotateVec(view_q, vx[0], vx[1], vx[2]);
						qRotateVec(view_q, vy[0], vy[1], vy[2]);
						qRotateVec(view_q, vz[0], vz[1], vz[2]);
						auto proj2 = [&](double X, double Y, double Z, int& ox, int& oy) {
							ox = gizOX + (int)((X * 0.5 + 0.5) * gizSize);
							oy = gizOY + (int)((-Y * 0.5 + 0.5) * gizSize);
							};
						int ax, ay;
						proj2(0, 0, 0, ax, ay);
						int xax, xay, yax, yay, zax, zay;
						proj2(vx[0], vx[1], vx[2], xax, xay);
						proj2(vy[0], vy[1], vy[2], yax, yay);
						proj2(vz[0], vz[1], vz[2], zax, zay);
						HPEN	px2 = CreatePen(PS_SOLID, 2, RGB(255, 0, 0));
						HPEN	py2 = CreatePen(PS_SOLID, 2, RGB(0, 255, 0));
						HPEN	pz2 = CreatePen(PS_SOLID, 2, RGB(0, 128, 255));
						HGDIOBJ oldA = SelectObject(hdc, px2);
						MoveToEx(hdc, ax, ay, NULL);
						LineTo(hdc, xax, xay);
						SelectObject(hdc, py2);
						MoveToEx(hdc, ax, ay, NULL);
						LineTo(hdc, yax, yay);
						SelectObject(hdc, pz2);
						MoveToEx(hdc, ax, ay, NULL);
						LineTo(hdc, zax, zay);
						SelectObject(hdc, oldA);
						DeleteObject(px2);
						DeleteObject(py2);
						DeleteObject(pz2);
						TextOutA(hdc, xax + 2, xay - 10, "X", 1);
						TextOutA(hdc, yax + 2, yay - 10, "Y", 1);
						TextOutA(hdc, zax + 2, zay - 10, "Z", 1);
						};
					drawGizmo();
				}
				SelectObject(hdc, op);
				DeleteObject(boxP);
				SelectObject(hdc, oldBr);
				bottom_y += ph + 40;
			}
			// (Removed) 3D transform triads: triads are no longer drawn as separate panels.
			// Flip
			BitBlt(hdc_win, 0, 0, W, H, hdc, 0, 0, SRCCOPY);
			DeleteObject(hbm);
			DeleteDC(hdc);
			EndPaint(hWnd, &ps);
			ClampTimeline(hWnd);
		}

		void BuildDatasets()
		{
			// PERF FIX: Clear any previously built datasets before rebuilding.
			// Without this, repeated calls (e.g., after multiple LoadTelemetry or SaveTelemetry cycles)
			// append to existing vectors causing unbounded memory growth and increasingly sluggish UI.
			plot_data.clear();
			cat_data.clear();
			point2d_data.clear();
			point3d_data.clear();
			transform3d_data.clear();
			range2d.clear();
			range3d.clear();
			numeric_range.clear();
			// Optionally clear pin/search state if stale (leave pinned_keys so user preference persists).
			label_hits.clear();
			pin_hits.clear();
			max_events_per_frame = 0;
			max_event_name_length = 0;
			for (const auto& fr : frames)
			{
				if ((int)fr.events.size() > max_events_per_frame)
					max_events_per_frame = (int)fr.events.size();
				for (const auto& ev : fr.events)
					max_event_name_length = std::max(max_event_name_length, ev.name.size());
			}
			std::set<std::string> keys;
			for (const auto& fr : frames)
				for (const auto& kv : fr.tele)
					keys.insert(kv.first);
			for (const auto& key : keys)
			{
				bool   is_cat = false, is_bool = true;
				double mn = DBL_MAX, mx = -DBL_MAX;
				for (const auto& fr : frames)
				{
					auto it = fr.tele.find(key);
					if (it == fr.tele.end())
						continue;
					const Var& v = it->second;
					if (std::holds_alternative<std::string>(v))
					{
						is_cat = true;
						is_bool = false;
					}
					else
					{
						double d =
							std::holds_alternative<int>(v) ? (double)std::get<int>(v) : (double)std::get<float>(v);
						if (d != 0.0 && d != 1.0)
							is_bool = false;
						mn = std::min(mn, d);
						mx = std::max(mx, d);
					}
				}
				bool treat_bool = (!is_cat && is_bool && mn == 0.0 && mx == 1.0);
				if (is_cat || treat_bool)
				{
					auto& vec = cat_data[key];
					vec.reserve(frames.size());
					for (const auto& fr : frames)
					{
						auto it = fr.tele.find(key);
						if (it == fr.tele.end())
						{
							vec.push_back("");
							continue;
						}
						const Var& v = it->second;
						if (std::holds_alternative<std::string>(v))
							vec.push_back(std::get<std::string>(v));
						else
						{
							double d =
								std::holds_alternative<int>(v) ? (double)std::get<int>(v) : (double)std::get<float>(v);
							vec.push_back(d == 0.0 ? "false" : "true");
						}
					}
				}
				else
				{
					auto& vec = plot_data[key];
					vec.reserve(frames.size());
					for (const auto& fr : frames)
					{
						auto it = fr.tele.find(key);
						if (it == fr.tele.end())
						{
							vec.push_back(0.0);
							continue;
						}
						const Var& v = it->second;
						double	   d =
							std::holds_alternative<int>(v) ? (double)std::get<int>(v) : (double)std::get<float>(v);
						vec.push_back(d);
					}
					numeric_range[key] = std::make_pair(mn == DBL_MAX ? 0.0 : mn, mx == -DBL_MAX ? 0.0 : mx);
				}
			}
			std::set<std::string> p2k, p3k, t3k;
			for (const auto& fr : frames)
			{
				for (auto& kv : fr.p2d)
					p2k.insert(kv.first);
				for (auto& kv : fr.p3d)
					p3k.insert(kv.first);
				for (auto& kv : fr.t3d)
					t3k.insert(kv.first);
			}
			for (const auto& key : p2k)
			{
				Range2D r{ FLT_MAX, -FLT_MAX, FLT_MAX, -FLT_MAX };
				auto& vec = point2d_data[key];
				vec.reserve(frames.size());
				for (const auto& fr : frames)
				{
					auto it = fr.p2d.find(key);
					if (it != fr.p2d.end())
					{
						vec.push_back(it->second);
						r.minx = std::min(r.minx, it->second.x);
						r.maxx = std::max(r.maxx, it->second.x);
						r.miny = std::min(r.miny, it->second.y);
						r.maxy = std::max(r.maxy, it->second.y);
					}
					else
						vec.push_back(Vec2f{ 0, 0 });
				}
				range2d[key] = r;
			}
			for (const auto& key : p3k)
			{
				Range3D r{ FLT_MAX, -FLT_MAX, FLT_MAX, -FLT_MAX, FLT_MAX, -FLT_MAX };
				auto& vec = point3d_data[key];
				vec.reserve(frames.size());
				for (const auto& fr : frames)
				{
					auto it = fr.p3d.find(key);
					if (it != fr.p3d.end())
					{
						vec.push_back(it->second);
						r.minx = std::min(r.minx, it->second.x);
						r.maxx = std::max(r.maxx, it->second.x);
						r.miny = std::min(r.miny, it->second.y);
						r.maxy = std::max(r.maxy, it->second.y);
						r.minz = std::min(r.minz, it->second.z);
						r.maxz = std::max(r.maxz, it->second.z);
					}
					else
						vec.push_back(Vec3f{ 0, 0, 0 });
				}
				range3d[key] = r;
			}
			for (const auto& key : t3k)
			{
				Range3D r{ FLT_MAX, -FLT_MAX, FLT_MAX, -FLT_MAX, FLT_MAX, -FLT_MAX };
				auto& vec = transform3d_data[key];
				vec.reserve(frames.size());
				for (const auto& fr : frames)
				{
					auto it = fr.t3d.find(key);
					if (it != fr.t3d.end())
					{
						vec.push_back(it->second);
						r.minx = std::min(r.minx, it->second.pos.x);
						r.maxx = std::max(r.maxx, it->second.pos.x);
						r.miny = std::min(r.miny, it->second.pos.y);
						r.maxy = std::max(r.maxy, it->second.pos.y);
						r.minz = std::min(r.minz, it->second.pos.z);
						r.maxz = std::max(r.maxz, it->second.pos.z);
					}
					else
						vec.push_back(Transform3D{ Vec3f{ 0, 0, 0 }, Vec3f{ 0, 0, 0 }, Vec3f{ 1, 1, 1 } });
				}
				range3d[key] = r;
			}
			// Ensure transforms appear in 3D point panels even without a matching point stream
			for (const auto& key : t3k)
			{
				if (point3d_data.find(key) == point3d_data.end())
				{
					auto& tvec = transform3d_data[key];
					auto& pvec = point3d_data[key];
					pvec.reserve(tvec.size());
					for (const auto& t : tvec)
						pvec.push_back(t.pos);
					// range3d[key] was set from transforms above
				}
			}
		}

		// Pre-decode a small batch of early frames to force MF graph & avrt scheduling initialization before user
		// scrubs.
		void PrewarmDecoder(int framesToWarm)
		{
			if (decoder_warmed || !video_mode)
				return;
			if (reader.OpenHr() != S_OK)
				return;
			if (frames.empty())
			{
				decoder_warmed = true;
				return;
			}
			int warmCount = std::min<int>(framesToWarm, (int)frames.size());
			for (int i = 0; i < warmCount; ++i)
			{
				HBITMAP hb = nullptr;
				int		w = 0, h = 0;
				HRESULT hrSeq = reader.DecodeFrameSequential((uint64_t)i, hb, w, h);
				if (SUCCEEDED(hrSeq) && hb)
				{
					// Clone for cache reuse
					HDC		hdcSys = GetDC(nullptr);
					HDC		srcDC = CreateCompatibleDC(hdcSys);
					HGDIOBJ oldSrc = SelectObject(srcDC, hb);
					BITMAP	bm{};
					GetObject(hb, sizeof(bm), &bm);
					int		   cw = bm.bmWidth, ch = bm.bmHeight;
					BITMAPINFO bi{};
					bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
					bi.bmiHeader.biWidth = cw;
					bi.bmiHeader.biHeight = ch;
					bi.bmiHeader.biPlanes = 1;
					bi.bmiHeader.biBitCount = 32;
					bi.bmiHeader.biCompression = BI_RGB;
					void* bits = nullptr;
					HBITMAP cloneBmp = CreateDIBSection(hdcSys, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
					if (cloneBmp && bits)
					{
						HDC		dstDC = CreateCompatibleDC(hdcSys);
						HGDIOBJ oldDst = SelectObject(dstDC, cloneBmp);
						BitBlt(dstDC, 0, 0, cw, ch, srcDC, 0, 0, SRCCOPY);
						SelectObject(dstDC, oldDst);
						DeleteDC(dstDC);
						if (frame_cache.size() >= frame_cache_capacity)
						{
							auto& front = frame_cache.front();
							if (front.bmp)
								DeleteObject(front.bmp);
							frame_cache.pop_front();
						}
						frame_cache.push_back(DecodedFrameCacheEntry{ (size_t)i, cloneBmp, cw, ch, GetTickCount() });
					}
					else if (cloneBmp)
					{
						DeleteObject(cloneBmp);
					}
					SelectObject(srcDC, oldSrc);
					DeleteDC(srcDC);
					ReleaseDC(nullptr, hdcSys);
					DeleteObject(hb);
				}
			}
			decoder_warmed = true;
		}

		// File dialog helpers (wide char, single-selection)
		bool PromptSaveFile(std::wstring& outPath)
		{
			wchar_t		  buf[MAX_PATH] = L"telemetry.tlm"; // default filename
			OPENFILENAMEW ofn{};
			ofn.lStructSize = sizeof(ofn);
			ofn.hwndOwner = hwnd;
			ofn.lpstrFilter = L"Telemetry Files (*.tlm)\0*.tlm\0All Files (*.*)\0*.*\0";
			ofn.lpstrFile = buf;
			ofn.nMaxFile = MAX_PATH;
			ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
			ofn.lpstrDefExt = L"tlm";
			ofn.lpstrTitle = L"Export Selected Range";
			if (GetSaveFileNameW(&ofn))
			{
				outPath = buf;
				return true;
			}
			return false;
		}
		bool PromptSaveRangeFile(std::wstring& outPath)
		{
			wchar_t		  buf[MAX_PATH] = L"telemetry_range.tlm";
			OPENFILENAMEW ofn{};
			ofn.lStructSize = sizeof(ofn);
			ofn.hwndOwner = hwnd;
			ofn.lpstrFilter = L"Telemetry Files (*.tlm)\0*.tlm\0All Files (*.*)\0*.*\0";
			ofn.lpstrFile = buf;
			ofn.nMaxFile = MAX_PATH;
			ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
			ofn.lpstrDefExt = L"tlm";
			ofn.lpstrTitle = L"Export Selected Range";
			if (GetSaveFileNameW(&ofn))
			{
				outPath = buf;
				return true;
			}
			return false;
		}
		bool PromptOpenFile(std::wstring& outPath)
		{
			wchar_t		  buf[MAX_PATH] = L"";
			OPENFILENAMEW ofn{};
			ofn.lStructSize = sizeof(ofn);
			ofn.hwndOwner = hwnd;
			ofn.lpstrFilter = L"Telemetry Files (*.tlm)\0*.tlm\0All Files (*.*)\0*.*\0";
			ofn.lpstrFile = buf;
			ofn.nMaxFile = MAX_PATH;
			ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
			ofn.lpstrDefExt = L"tlm";
			ofn.lpstrTitle = L"Load Telemetry";
			if (GetOpenFileNameW(&ofn))
			{
				outPath = buf;
				return true;
			}
			return false;
		}
	};

} // namespace Telemetry

#endif // ANGELIC_TELEMETRY_DISABLE

#endif // TELEMETRY_VIEWER2_H