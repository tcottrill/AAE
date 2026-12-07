#include <cmath>
#include <algorithm>
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <mutex>
#define NOMINMAX
// <windows.h> and win32/win32_private.h removed in Phase 3c - the only Win32
// use in this file was GetClientRect(win_get_window()) for the snapshot size,
// which ISystemWindow::ClientWidth/Height provides portably. See TEX::Snapshot.

#include "sys_texture.h"
#include "sys_gl.h"
#include "sys_log.h"
#include "sys_window.h"
#include "sys_fileio.h"

#include "png_loader.h"
#include "image_flip.h"

TEX::TEX() = default;

TEX::~TEX() {
	if (texid) {
		glDeleteTextures(1, &texid);
	}
}

TEX::TEX(const std::string& filename, const std::string& archive, int filter, bool modernGL)
	: name(filename), archive(archive), loaded(false), filter(filter), modernGL(modernGL)
{
	image_set_flip_vertically_on_load(1);
	
	unsigned char* image_data = nullptr;

	if (archive.empty()) {
			image_data = png_loader::load(filename.c_str(), &width, &height, &comp, png_loader::rgba);
		
	}
	else {
		unsigned char* zip_data = loadZip(archive.c_str(), filename.c_str());
		size_t zsize = getLastZSize();
		int buffer_size = static_cast<int>(zsize);
		comp = 4;
		image_data = png_loader::load_from_memory(zip_data, buffer_size, &width, &height, &comp, png_loader::rgba);
		free(zip_data);   // the decoder returns its own buffer; the archive bytes are no longer needed
	}

	if (!image_data) {
		LOG_INFO("ERROR: Could not load texture %s", filename.c_str());
		return;
	}

	if ((width & (width - 1)) || (height & (height - 1))) {
		LOG_INFO("WARNING: Texture %s is not power-of-two.", filename.c_str());
	}

	glGenTextures(1, &texid);
	glBindTexture(GL_TEXTURE_2D, texid);

	check_gl_error();

	if (!modernGL) {
		// OpenGL 2.x legacy path
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, image_data);

		switch (filter) {
		case FILTER_MIPMAP_NEAREST:
			gluBuild2DMipmaps(GL_TEXTURE_2D, GL_RGBA, width, height, GL_RGBA, GL_UNSIGNED_BYTE, image_data);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			break;
		case FILTER_MIPMAP_LINEAR:
			gluBuild2DMipmaps(GL_TEXTURE_2D, GL_RGBA, width, height, GL_RGBA, GL_UNSIGNED_BYTE, image_data);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			break;
		case FILTER_NEAREST:
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			break;
		default: // FILTER_LINEAR
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			break;
		}
	}
	else {
		// Modern OpenGL path
		int mipLevels = static_cast<int>(std::floor(std::log2(std::max(width, height)))) + 1;
		glTexStorage2D(GL_TEXTURE_2D, mipLevels, GL_RGBA8, width, height);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, image_data);

		switch (filter) {
		case FILTER_MIPMAP_NEAREST:
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glGenerateMipmap(GL_TEXTURE_2D);
			break;
		case FILTER_MIPMAP_LINEAR:
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glGenerateMipmap(GL_TEXTURE_2D);
			break;
		case FILTER_NEAREST:
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			break;
		default: // FILTER_LINEAR
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			break;
		}
	}

	check_gl_error();

	if (aaegl_has_extension("GL_EXT_texture_filter_anisotropic")) {
		GLfloat maxAniso = 0.0f;
		glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &maxAniso);
		glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, maxAniso);
	}

	png_loader::image_free(image_data);

	loaded = true;

	LOG_INFO("Texture Loaded: ID=%u Size=%dx%d Components=%d File=%s", texid, width, height, comp, name.c_str());
}

void TEX::UseTexture(bool linear, bool mipmapping) const {
	glBindTexture(GL_TEXTURE_2D, texid);

	GLint minFilter, magFilter;

	if (linear) {
		magFilter = GL_LINEAR;
		minFilter = mipmapping ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR;
	}
	else {
		magFilter = GL_NEAREST;
		minFilter = mipmapping ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST;
	}

	// Only legal for mutable textures in legacy GL
	if (!modernGL) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minFilter);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, magFilter);
	}
	else {
		// For immutable storage, filtering must have been set at creation time
		// Still safe to call, but only useful if texture is mutable or
		// OpenGL accepts override (some implementations do)
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minFilter);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, magFilter);
	}
}

void TEX::SetBlendMode(bool alphaTest) const {
	if (alphaTest) {
		glEnable(GL_ALPHA_TEST);
		glDisable(GL_BLEND);
		glAlphaFunc(GL_GREATER, 0.5f);
	}
	else {
		glDisable(GL_ALPHA_TEST);
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	}
}

rtex_t TEX::GetTexID() const {
	return texid;
}

TextureInfo TEX::GetInfo() const {
	return TextureInfo{
		width,
		height,
		comp,
		name,
		archive,
		loaded
	};
}

// -----------------------------------------------------------------------------
// SaveFramebufferToPNG
// Static helper to dump the current framebuffer (bottom-left origin) to PNG
// -----------------------------------------------------------------------------
void TEX::SaveFramebufferToPNG(int width, int height, const std::string& filename, const std::string& folder)
{
	std::vector<unsigned char> buffer(static_cast<size_t>(width) * height * 4);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, buffer.data());


	// Force RGB = 0 to have alpha = 0
	for (int y = 0; y < height; ++y) {
		for (int x = 0; x < width; ++x) {
			unsigned char* px = &buffer[(y * width + x) * 4];
			if (px[0] == 0 && px[1] == 0 && px[2] == 0)
				px[3] = 0; // set alpha to 0
		}
	}

	// Flip vertically
	for (int y = 0; y < height / 2; ++y) {
		std::swap_ranges(
			buffer.data() + y * width * 4,
			buffer.data() + (y + 1) * width * 4,
			buffer.data() + (height - y - 1) * width * 4
		);
	}

	std::string outName = filename;
	std::filesystem::path pathCheck(outName);
	if (!pathCheck.has_extension())
		outName += ".png";

	std::filesystem::path outPath;
	if (!folder.empty()) {
		std::filesystem::create_directories(folder);
		outPath = std::filesystem::path(folder) / outName;
	}
	else {
		outPath = outName;
	}

	if (!png_loader::write_png(outPath, width, height, 4, buffer.data(), static_cast<size_t>(width) * 4)) {
		const char* why = png_loader::failure_reason();
		LOG_ERROR("Sprite snapshot - could not save %s: %s", outPath.string().c_str(), why ? why : "unknown error");
		return;
	}
	LOG_INFO("Sprite snapshot saved: %s", outPath.string().c_str());
}


void TEX::Snapshot(const std::string& filename, const std::string& folder) {
	// Portable: the window contract reports its own client size, so this works
	// on Win32 and X11 alike without a RECT or a platform window handle.
	ISystemWindow& win = GetSystemWindow();
	int width  = win.ClientWidth();
	int height = win.ClientHeight();

	if (width <= 0 || height <= 0) {
		LOG_ERROR("TEX::Snapshot - invalid window size");
		return;
	}

	std::vector<unsigned char> buffer(static_cast<size_t>(width) * height * 4);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, buffer.data());

	for (int y = 0; y < height / 2; ++y) {
		std::swap_ranges(buffer.data() + y * width * 4,
			buffer.data() + (y + 1) * width * 4,
			buffer.data() + (height - y - 1) * width * 4);
	}

	std::string outName = filename;
	if (outName.empty()) {
		const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
		tm tmNow{};
	#ifdef _WIN32
	localtime_s(&tmNow, &now);
#else
	localtime_r(&now, &tmNow);   // NOTE: reversed argument order vs localtime_s
#endif

		std::ostringstream oss;
		oss << std::put_time(&tmNow, "%Y%m%d_%H%M%S");
		std::string stamp = oss.str();

		outName = std::string("snapshot") + "_" + stamp + ".png";
	}
	else {
		std::filesystem::path pathCheck(outName);
		if (!pathCheck.has_extension()) {
			outName += ".png";
		}
	}

	std::filesystem::path outPath;
	if (!folder.empty()) {
		std::filesystem::create_directories(folder);
		outPath = std::filesystem::path(folder) / outName;
	}
	else {
		outPath = outName;
	}

	if (!png_loader::write_png(outPath, width, height, 4, buffer.data(), static_cast<size_t>(width) * 4)) {
		const char* why = png_loader::failure_reason();
		LOG_ERROR("Snapshot - could not save %s: %s", outPath.string().c_str(), why ? why : "unknown error");
		return;
	}
	LOG_INFO("Snapshot saved: %s", outPath.string().c_str());
}