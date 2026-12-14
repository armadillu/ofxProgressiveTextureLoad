// Build as the only app source with OFX_PTL_CACHE_TEST defined for the target.
#include "ProgressiveTextureLoadQueue.h"
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using Loader = ofxProgressiveTextureLoad;
using Event = Loader::ProgressiveTextureLoadEvent;
using Pixels = std::vector<unsigned char>;
constexpr uint64_t budget = 256ULL << 20;
std::atomic<bool> blockDecode{false};
std::atomic<int> waiting{0};

void check(bool ok, const char * message){
	if(!ok) throw std::runtime_error(message);
}

template<class Condition>
void until(Condition done){
	auto deadline = ofGetElapsedTimeMillis() + 10000;
	while(!done()){
		check(ofGetElapsedTimeMillis() < deadline, "Test timed out");
		ofSleepMillis(1);
	}
}

std::vector<fs::path> entries(const fs::path & directory){
	std::vector<fs::path> paths;
	if(fs::is_directory(directory)){
		for(auto & item : fs::directory_iterator(directory)){
			if(item.path().extension() == ".mips") paths.push_back(item.path());
		}
	}
	return paths;
}

Pixels readback(ofTexture & texture){
	Pixels bytes;
	int width = texture.getWidth(), height = texture.getHeight();
	texture.bind();
	GLint base = -1;
	glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base);
	check(base == 0, "Level zero was not exposed");
	for(int level = 0; ; ++level){
		auto offset = bytes.size();
		bytes.resize(offset + width * height * 4);
		glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data() + offset);
		check(glGetError() == GL_NO_ERROR, "GL readback failed");
		if(width == 1 && height == 1) break;
		width = std::max(1, width / 2);
		height = std::max(1, height / 2);
	}
	texture.unbind();
	return bytes;
}

struct Request{
	ofTexture texture;
	Loader loader;
	int draws = 0, finals = 0;
	float drawableMs = 0, readyMs = 0, maxUpdateMs = 0;

	Pixels run(const fs::path & path, const fs::path & directory, bool block = false, bool cancel = false,
			   int filter = Loader::RESIZE_CUBIC, uint64_t limit = budget){
		loader.setup(&texture, filter);
		loader.setMipmapCache(directory.string(), limit);
		loader.setTargetTimePerFrame(2);
		auto drawable = loader.textureDrawable.newListener([&](Event & event){
			++draws;
			drawableMs = event.elapsedTime * 1000;
			check(event.readyToDraw && !event.fullyLoaded, "Invalid drawable event");
			GLint base = -1, last = -1;
			glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base);
			glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &last);
			check(last - base == 2, "Expected exactly three complete levels");
			if(cancel) loader.stopLoadingAsap();
		});
		auto ready = loader.textureReady.newListener([&](Event & event){
			++finals;
			readyMs = event.elapsedTime * 1000;
			check(!loader.getThread().joinable(), "Ready before join");
			check(event.ok && event.fullyLoaded != cancel && event.canceledLoad == cancel, "Unexpected load result");
		});
		blockDecode = block;
		loader.loadTexture(path.string(), true);
		if(block){
			until([&]{ return waiting == 1; });
			until([&]{
				loader.update();
				return draws == 1;
			});
			for(int i = 0; i < 5; ++i) loader.update();
			check(!finals && loader.isRunning() && blockDecode, "No preview during blocked decode");
			blockDecode = false;
		}
		until([&]{
			const auto start = ofGetElapsedTimeMicros();
			loader.update();
			maxUpdateMs = std::max(maxUpdateMs, (ofGetElapsedTimeMicros() - start) / 1000.0f);
			return !loader.isBusy();
		});
		loader.update();
		check(draws == 1 && finals == 1, "Missing or duplicate event");
		return cancel ? Pixels{} : readback(texture);
	}
};

void compare(const fs::path & path, const fs::path & directory){
	Request cold, warm;
	auto reference = cold.run(path, directory);
	until([&]{ return entries(directory).size() == 1; });
	check(warm.run(path, directory) == reference, "Cold/warm pixels differ");
	std::cout << path.filename() << " drawable / ready / longest update (ms)\n";
	for(auto * request : {&cold, &warm}){
		std::cout << (request == &cold ? "cold " : "warm ") << request->drawableMs << " / "
				  << request->readyMs << " / " << request->maxUpdateMs << std::endl;
	}
	check(Request{}.run(path, directory, true) == reference, "Blocked warm readback differs");
	Request{}.run(path, directory, true, true);
}

void previewSizes(const fs::path & path, const fs::path & directory){
	// The 129 x 65 fixture has levels 0 through 7. Even with ample upload
	// time, draw() should observe the chosen level and each sharper one.
	// 48 is equally close to 64 and 32. Prefer the larger mip.
	for(auto [size, first] : std::vector<std::pair<int, int>>{{256, 0}, {128, 0}, {48, 1}, {47, 2}, {1, 7}}){
		ofTexture texture;
		Loader loader;
		loader.setup(&texture);
		loader.setTargetTimePerFrame(100);
		loader.setMipmapCache(directory.string(), budget);
		loader.setFirstDrawableMipSize(size);
		int draws = 0;
		auto listener = loader.textureDrawable.newListener([&](Event &){ ++draws; });
		loader.loadTexture(path.string(), true);
		loader.setFirstDrawableMipSize(0);
		std::vector<int> observed;
		until([&]{
			loader.update();
			if(draws){
				GLint level = -1;
				texture.bind();
				glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &level);
				texture.unbind();
				if(observed.empty() || observed.back() != level) observed.push_back(level);
			}
			return !loader.isBusy();
		});
		std::vector<int> expected;
		for(int level = first; level >= 0; --level) expected.push_back(level);
		check(draws == 1 && observed == expected, "Skipped or incorrect drawable mip level");
	}
	Request reset;
	reset.loader.setFirstDrawableMipSize(32);
	reset.loader.setFirstDrawableMipSize(0);
	reset.run(path, directory);
}

void bypass(const fs::path & path, const fs::path & directory){
	ofTexture texture;
	Loader loader;
	int finals = 0;
	auto ready = loader.textureReady.newListener([&](Event & event){
		check(event.fullyLoaded, "Bypassed load failed");
		++finals;
	});
	for(int i = 0; i < 4; ++i){
		loader.setup(&texture, Loader::RESIZE_CUBIC, i == 3);
		if(i > 0) loader.setMipmapCache(directory.string(), i == 1 ? 0 : budget);
		loader.loadTexture(path.string(), i != 2);
		until([&]{ loader.update(); return !loader.isBusy(); });
	}
	check(finals == 4 && !fs::exists(directory), "Bypassed request populated the cache");
}

void queueTest(const fs::path & path, const fs::path & directory){
	auto * queue = ProgressiveTextureLoadQueue::instance();
	queue->setMipmapCache(directory.string(), budget);
	ofTexture textures[2];
	int finals = 0;
	ofEventListeners listeners;
	for(auto & texture : textures){
		auto * loader = queue->loadTexture(path.string(), &texture, true, false, Loader::RESIZE_CUBIC, false);
		listeners.push(loader->textureReady.newListener([&](Event & event){
			check(event.fullyLoaded && !event.who->getThread().joinable(), "Queue completion failed");
			++finals;
		}));
	}
	queue->setMipmapCache("", 0);
	ofEventArgs args;
	until([&]{
		queue->update(args);
		return queue->getNumPendingTextures() == 0;
	});
	check(finals == 2 && readback(textures[0]) == readback(textures[1]), "Concurrent loads differ");
	until([&]{ return entries(directory).size() == 1; });

	// Both requests should draw while their decoders are paused. Replace the source
	// with different dimensions, then cancel one and verify the survivor restarts.
	int draws = 0;
	finals = 0;
	blockDecode = true;
	queue->setMipmapCache(directory.string(), budget);
	for(auto & texture : textures){
		queue->setFirstDrawableMipSize(&texture == &textures[0] ? 32 : 16);
		auto * loader = queue->loadTexture(path.string(), &texture, true, false, Loader::RESIZE_CUBIC, false);
		listeners.push(loader->textureDrawable.newListener([&](Event & event){
			GLint base = -1;
			glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base);
			check(base == (event.tex == &textures[0] ? 2 : 3), "Queue lost the requested preview level");
			++draws;
			if(event.tex == &textures[0]) event.who->stopLoadingAsap();
		}));
		listeners.push(loader->textureReady.newListener([&](Event & event){
			const bool canceled = event.tex == &textures[0];
			check(!event.who->getThread().joinable() && event.canceledLoad == canceled &&
				  event.fullyLoaded != canceled, "Unexpected queued result");
			++finals;
		}));
	}
	queue->setFirstDrawableMipSize(0);
	queue->update(args);
	until([&]{ return waiting == 2; });
	until([&]{ queue->update(args); return draws == 2; });
	check(!finals, "Early completion while blocked");
	ofPixels changed;
	changed.allocate(33, 17, 4);
	changed.set(127);
	check(ofSaveImage(changed, path.string()), "Could not replace source");
	blockDecode = false;
	until([&]{ queue->update(args); return queue->getNumPendingTextures() == 0; });
	queue->setMipmapCache("", 0);
	check(draws == 2 && finals == 2, "Duplicate queue callbacks");
	check(readback(textures[1]) == Request{}.run(path, {}), "Stale mipmaps after source replacement");
}

void recovery(const fs::path & path, const fs::path & directory){
	auto file = entries(directory).at(0);
	const auto size = fs::file_size(file);
	const auto reference = Request{}.run(path, directory);
	// Break the last payload after the smaller levels have already been published.
	std::fstream stream(file, std::ios::in | std::ios::out | std::ios::binary);
	stream.seekg(-1, std::ios::end);
	int original = stream.get();
	stream.seekp(-1, std::ios::end);
	stream.put(original ^ 255);
	stream.close();
	check(Request{}.run(path, directory, true) == reference, "Corrupt payload recovery failed");
	until([&]{
		std::ifstream in(file, std::ios::binary);
		in.seekg(-1, std::ios::end);
		return in.get() == original;
	});
	fs::resize_file(file, 12);
	check(Request{}.run(path, directory) == reference, "Truncated header recovery failed");
	until([&]{ return fs::file_size(file) == size; });
	auto nearest = Request{}.run(path, directory, false, false, Loader::RESIZE_NEAREST);
	check(nearest != reference, "Filter reused stale mipmaps");
	until([&]{ return entries(directory).size() == 2; });
	fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
	Request{}.run(path, directory);
	until([&]{ return entries(directory).size() == 3; });
	// A smaller budget on a hit must keep the most recently touched entry.
	Request{}.run(path, directory, true, false, Loader::RESIZE_CUBIC, size);
	until([&]{ return entries(directory).size() == 1; });
	Request{}.run(path, directory, true, false, Loader::RESIZE_CUBIC, size);
	Request{}.run(path, directory, false, false, Loader::RESIZE_AREA, size - 1);
	until([&]{ return entries(directory).empty(); });
	check(Request{}.run(path, path) == reference, "Unwritable cache broke source loading");
}
}

void beforeTextureDecode(const std::string &){
	if(!blockDecode) return;
	++waiting;
	const auto deadline = ofGetElapsedTimeMillis() + 12000;
	while(blockDecode && ofGetElapsedTimeMillis() < deadline) ofSleepMillis(1);
	--waiting;
	if(blockDecode) throw std::runtime_error("Blocked decode timed out");
}

int main(int argc, char ** argv){
	ofGLFWWindowSettings settings;
	settings.visible = false;
	settings.setSize(64, 64);
	auto window = ofCreateWindow(settings);
	const auto root = fs::temp_directory_path() / ("ptl-test-" + std::to_string(std::random_device{}()));
	try{
		check(fs::create_directory(root), "Could not create fixture directory");
		for(int channels : {1, 3, 4}){
			auto path = root / (std::to_string(channels) + ".png");
			ofPixels pixels;
			pixels.allocate(129, 65, channels);
			for(size_t i = 0; i < pixels.size(); ++i) pixels[i] = (i * 43 + i / 3) % 251;
			check(ofSaveImage(pixels, path.string()), "Could not write fixture");
			auto directory = root / std::to_string(channels);
			compare(path, directory);
			if(channels == 3){
				previewSizes(path, {});
				previewSizes(path, directory);
				bypass(path, root / "bypass");
				recovery(path, directory);
				queueTest(path, root / "queue");
			}
		}
		for(int i = 1; i < argc; ++i) compare(argv[i], root / ("sample-" + std::to_string(i)));
		check(Loader::getNumInstances() == 0, "Leaked loaders");
		fs::remove_all(root);
		std::cout << "Mipmap cache tests passed" << std::endl;
	}catch(const std::exception & error){
		std::cerr << root << ": " << error.what() << std::endl;
		return 1;
	}
}
