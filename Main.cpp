#include "rtt.h"
#include <map>
#include <string>
#include <variant>
#include <windows.h> // For Sleep
#include <cmath> // For sin, cos
#include <random>
#include <algorithm>

static int Run() {
	Telemetry::Viewer viewer;

	//std::mt19937 rng(12345);
	//std::uniform_real_distribution<float> noise(-0.5f, 0.5f);
	//std::uniform_real_distribution<float> step(-1.0f, 1.0f);
	//std::uniform_int_distribution<int> delay_ms_dist(10, 120);
	//std::vector<std::string> states = {"idle", "warmup", "run", "cooldown", "error"};
	//std::uniform_int_distribution<size_t> state_pick(0, states.size() - 1);

	//// Random walk for 2D and 3D points
	//float x2 = 0.0f, y2 = 0.0f;
	//float x3 = 0.0f, y3 = 0.0f, z3 = 0.0f;

	//for (int i = 0; i < 600; ++i) {
	//	std::map<std::string, Telemetry::Var> tele;
	//	tele["frame"] = i;
	//	tele["speed"] = static_cast<float>(std::sin(i / 40.0) * 20.0 + noise(rng) * 3.0f);
	//	tele["rpm"] = static_cast<float>(2000 + std::sin(i / 25.0) * 500.0 + noise(rng) * 50.0f);
	//	tele["temp"] = static_cast<float>(60.0 + std::cos(i / 100.0) * 10.0 + noise(rng));
	//	tele["active"] = (i % 7 < 4 ? 1 : 0);
	//	// Change state occasionally
	//	std::string state = states[(i / 30) % states.size()];
	//	tele["state"] = state;

	//	// 2D random walk (bounded)
	//	x2 += step(rng); y2 += step(rng);
	//	x2 = std::max(-50.0f, std::min(50.0f, x2));
	//	y2 = std::max(-50.0f, std::min(50.0f, y2));

	//	// 3D random walk (bounded)
	//	x3 += step(rng); y3 += step(rng); z3 += step(rng);
	//	x3 = std::max(-30.0f, std::min(30.0f, x3));
	//	y3 = std::max(-30.0f, std::min(30.0f, y3));
	//	z3 = std::max(-30.0f, std::min(30.0f, z3));

	//	// Package 2D/3D maps with multiple examples
	//	std::map<std::string, Gdiplus::PointF> p2;
	//	p2["pos2d"] = Gdiplus::PointF(x2, y2); // random walk
	//	// Circle
	//	float ang = i * 0.05f;
	//	p2["circle2d"] = Gdiplus::PointF(40.0f * std::cos(ang), 40.0f * std::sin(ang));
	//	// Lissajous figure
	//	float ax = 30.0f * std::sin(i * 0.07f);
	//	float ay = 20.0f * std::sin(i * 0.11f + 1.0f);
	//	p2["lissajous2d"] = Gdiplus::PointF(ax, ay);

	//	std::map<std::string, Telemetry::Vec3f> p3;
	//	p3["pos3d"] = Telemetry::Vec3f{x3, y3, z3}; // random walk
	//	// Helix
	//	float hAng = i * 0.08f;
	//	float hz = std::fmod(i * 0.5f, 40.0f) - 20.0f;
	//	p3["helix3d"] = Telemetry::Vec3f{20.0f * std::cos(hAng), 20.0f * std::sin(hAng), hz};
	//	// Tilted orbit
	//	float oAng = i * 0.04f;
	//	p3["orbit3d"] = Telemetry::Vec3f{25.0f * std::cos(oAng), 15.0f * std::sin(oAng + 0.6f), 10.0f * std::sin(oAng * 0.7f)};

	//	// Transforms: pose examples with orientation
	//	std::map<std::string, Telemetry::Transform3D> t3;
	//	// Random walk pose: yaw faces direction of travel in XY, pitch from Z delta
	//	float dx = step(rng), dy = step(rng), dz = step(rng);
	//	float yaw_deg = (float)(std::atan2(dy, dx) * 180.0 / M_PI);
	//	float pitch_deg = (float)(std::atan2(dz, std::sqrt(dx*dx + dy*dy)) * 180.0 / M_PI);
	//	t3["pose3d"] = Telemetry::Transform3D{ Telemetry::Vec3f{x3, y3, z3}, Telemetry::Vec3f{0.0f, pitch_deg, yaw_deg}, Telemetry::Vec3f{1.0f,1.0f,1.0f} };
	//	// Ensure matching point series exist so transforms overlay in the 3D plots
	//	p3["pose3d"] = Telemetry::Vec3f{x3, y3, z3};
	//	// Helix pose: yaw along tangent of helix circle
	//	float hyaw_deg = (float)(std::atan2(20.0f * std::cos(hAng), -20.0f * std::sin(hAng)) * 180.0 / M_PI);
	//	t3["helixPose"] = Telemetry::Transform3D{ Telemetry::Vec3f{20.0f * std::cos(hAng), 20.0f * std::sin(hAng), hz}, Telemetry::Vec3f{0.0f, 0.0f, hyaw_deg}, Telemetry::Vec3f{1.0f,1.0f,1.0f} };
	//	p3["helixPose"] = Telemetry::Vec3f{20.0f * std::cos(hAng), 20.0f * std::sin(hAng), hz};

	//	// Variable delay between frames
	//	int delay = delay_ms_dist(rng);
	//	viewer.Capture(tele, delay, p2, p3, t3);
	//	// Simulate actual time passing (optional for demo)
	//	// Sleep(delay);
	//}

	viewer.Show();
	return 0;
}

// Windows subsystem entry (no console window)
int APIENTRY wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    return Run();
}