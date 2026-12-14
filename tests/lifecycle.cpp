#include "ProgressiveTextureLoadQueue.h"
#include <array>
#include <future>
#include <stdexcept>

namespace {
using Loader = ofxProgressiveTextureLoad;
using Event = Loader::ProgressiveTextureLoadEvent;

void check(bool ok, const char * message){
	if(!ok) throw std::runtime_error(message);
}

class BlockedWorker : public SimpleThread{
public:
	std::promise<void> release;
	void threadedFunction() override { release.get_future().wait(); }
};

void testWait(){
	BlockedWorker worker;
	worker.startThread();
	worker.waitForThread(1);
	check(worker.isRunning() && worker.getThread().joinable(), "Timeout lost the worker");
	worker.release.set_value();
	worker.waitForThread();
	check(worker.isDone() && !worker.getThread().joinable(), "Worker was not joined");
}

void checkMipmaps(ofTexture & texture){
	int width = texture.getWidth(), height = texture.getHeight();
	texture.bind();
	for(int level = 0; ; ++level){
		GLint w = 0, h = 0;
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_WIDTH, &w);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_HEIGHT, &h);
		check(w == width && h == height, "Missing or incorrectly sized mipmap");
		if(width == 1 && height == 1) break;
		width = std::max(1, width / 2);
		height = std::max(1, height / 2);
	}
	texture.unbind();
}

void testStandalone(const std::string & path, int repeats){
	ofTexture texture;
	Loader loader;
	loader.setup(&texture, Loader::RESIZE_AREA, false);
	int completed = 0;
	bool cancelWhenDrawable = false;
	bool reloadOnCompletion = false;
	Event result;
	auto ready = loader.textureReady.newListener([&](Event & event){
		check(!loader.getThread().joinable(), "Completion before join");
		result = event;
		++completed;
		if(reloadOnCompletion){
			reloadOnCompletion = false;
			loader.loadTexture(path, false);
		}
	});
	auto drawable = loader.textureDrawable.newListener([&](Event &){
		if(cancelWhenDrawable) loader.stopLoadingAsap();
	});

	auto finish = [&]{
		int before = completed;
		loader.waitForThread();
		for(int i = 0; i < 1000 && loader.isBusy(); ++i) loader.update();
		loader.update();
		check(completed == before + 1 && loader.canBeDeleted(), "Expected one final event");
	};

	loader.loadTexture(path + ".missing", false);
	finish();
	check(!result.ok && !result.canceledLoad, "Missing file did not fail");

	loader.loadTexture(path, true);
	loader.stopLoadingAsap();
	finish();
	check(result.ok && result.canceledLoad && !result.fullyLoaded, "CPU cancellation failed");

	cancelWhenDrawable = true;
	loader.loadTexture(path, true);
	finish();
	check(result.canceledLoad && !result.readyToDraw, "Upload cancellation failed");
	cancelWhenDrawable = false;

	const std::array<int, 5> filters = {
		Loader::RESIZE_CUBIC, Loader::RESIZE_AREA, Loader::RESIZE_NEAREST,
		Loader::RESIZE_LINEAR, Loader::RESIZE_LANCZOS4
	};
	for(int i = 0; i < repeats; ++i){
		const bool mipmaps = i % 2 == 0;
		loader.setup(&texture, filters[(i / 2) % filters.size()]);
		loader.loadTexture(path, mipmaps);
		check(loader.isBusy() && !loader.canBeDeleted(), "Stale request state");
		finish();
		check(result.ok && result.fullyLoaded && texture.isAllocated(), "Reload failed");
		if(i == 0){
			ofPixels reference, uploaded;
			check(ofLoadImage(reference, path), "Could not decode reference image");
			texture.readToPixels(uploaded);
			check(uploaded.getWidth() == reference.getWidth() && uploaded.getHeight() == reference.getHeight()
				  && uploaded.getNumChannels() == reference.getNumChannels(), "Texture dimensions or channels changed");
		}
		if(mipmaps) checkMipmaps(texture);
	}
	// Exercise the normal nonblocking update path, including a callback starting the next load.
	int before = completed;
	reloadOnCompletion = true;
	loader.loadTexture(path, true);
	const auto deadline = ofGetElapsedTimeMillis() + 10000;
	while(loader.isBusy() && ofGetElapsedTimeMillis() < deadline){
		loader.update();
		ofSleepMillis(1);
	}
	check(completed == before + 2 && result.fullyLoaded && !loader.isBusy(), "Callback reload failed");
	loader.loadTexture(path, true); // Destroy while work may still be in flight.
}

struct QueueTest{
	ProgressiveTextureLoadQueue * queue = ProgressiveTextureLoadQueue::instance();
	ofTexture first, replacement;
	std::string path;
	int callbacks = 0;

	void onReady(Event & event){
		check(event.texturePath == path && event.elapsedTime >= 0, "Invalid request metadata");
		++callbacks;
		if(event.tex == &first){
			check(event.canceledLoad && callbacks == 1, "Duplicate or missing cancellation");
			auto * next = queue->loadTexture(path, &replacement, false, false, Loader::RESIZE_AREA, true);
			ofAddListener(next->textureReady, this, &QueueTest::onReady);
		}else{
			check(event.tex == &replacement && event.fullyLoaded, "Replacement failed");
		}
	}

	void run(){
		ofEventArgs args;
		auto * pending = queue->loadTexture(path, &first, false, false, Loader::RESIZE_AREA, false);
		ofAddListener(pending->textureReady, this, &QueueTest::onReady);
		pending->stopLoadingAsap();
		const auto deadline = ofGetElapsedTimeMillis() + 10000;
		while(queue->getNumPendingTextures() && ofGetElapsedTimeMillis() < deadline){
			queue->update(args);
			ofSleepMillis(1);
		}
		check(callbacks == 2 && queue->getNumPendingTextures() == 0, "Queue did not drain");
	}
};
}

int main(int argc, char ** argv){
	if(argc < 2) return 2;
	ofGLFWWindowSettings settings;
	settings.visible = false;
	settings.setSize(64, 64);
	auto window = ofCreateWindow(settings);
	try{
		testWait();
		testStandalone(argv[1], argc > 2 ? std::stoi(argv[2]) : 100);
		QueueTest test;
		test.path = argv[1];
		test.run();
		check(Loader::getNumInstances() == 0, "Live loaders after teardown");
		std::cout << "Texture loader lifecycle tests passed" << std::endl;
	}catch(const std::exception & e){
		std::cerr << e.what() << std::endl;
		return 1;
	}
}
