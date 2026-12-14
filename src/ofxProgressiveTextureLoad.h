//
//  ofxProgressiveTextureLoad.h
//  BaseApp
//
//  Created by Oriol Ferrer Mesiˆ on 16/09/14.
//
//

#pragma once

#include "ofMain.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

// Optional: add ofxTurboJpeg to the project and define this here or in the build settings.
// #define USE_OFX_TURBOJPEG

//define OFX_PROG_TEX_LOADER_MEASURE_TIMINGS in your preProcessor macros to measure timings with ofxTimeMeasurements

#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
	#include "ofxTimeMeasurements.h"
#endif

class SimpleThread{
public:

	SimpleThread(): state(IDLE){}

	bool startThread(){
		std::lock_guard<std::mutex> lock(mutex);
		if(state == RUNNING){
			ofLogError("SimpleThread") << "can't start thread as its already running!";
			return false;
		}
		if(thread.joinable()) thread.join();
		state = RUNNING;
		try{
			thread = std::thread(&SimpleThread::runThread, this);
		}catch(const std::system_error & e){
			state = IDLE;
			ofLogError("SimpleThread") << "Failed to start worker: " << e.what();
			return false;
		}
		return true;
	}

	void waitForThread(long milliseconds = -1){
		std::unique_lock<std::mutex> lock(mutex);
		auto finished = [this]{ return state != RUNNING; };
		if(milliseconds == -1){
			condition.wait(lock, finished);
		}else if(!condition.wait_for(lock, std::chrono::milliseconds(milliseconds), finished)){
			ofLogWarning("SimpleThread") << "Timed out waiting for thread after " << milliseconds << " ms";
			return;
		}
		if(thread.joinable()) thread.join();
	}

	virtual void threadedFunction() = 0; //you want your subclass to implement this method

	bool isRunning(){return state == RUNNING;}
	bool isDone(){return state == DONE;}
	std::thread& getThread(){return thread;}

protected:

	enum State{ IDLE, RUNNING, DONE };

	void runThread(){
		try{
			threadedFunction();
		}catch(const std::exception & e){
			ofLogError("SimpleThread") << "Worker failed: " << e.what();
		}catch(...){
			ofLogError("SimpleThread") << "Unexpected worker exception";
		}
		{
			std::lock_guard<std::mutex> lock(mutex);
			state = DONE;
		}
		condition.notify_all();
	}

	std::thread thread;
	std::atomic<State> state;

	std::condition_variable condition;
	std::mutex mutex;
};


////////////////////////////////////////////////////////////////////////////////////////////////////////////


class ofxProgressiveTextureLoad : public SimpleThread{

	friend class ProgressiveTextureLoadQueue;
	
public:

	ofxProgressiveTextureLoad();
	~ofxProgressiveTextureLoad();

	// Keep the original interpolation IDs for existing callers and saved settings.
	enum ResizeQuality{
		RESIZE_NEAREST = 0,
		RESIZE_LINEAR = 1,
		RESIZE_CUBIC = 2,
		RESIZE_AREA = 3,
		RESIZE_LANCZOS4 = 4
	};

	//if using ARB Textures, no resize is necessary!
	//you cant create mipmaps if using ARB!
	void setup(ofTexture* tex, int resizeQuality = RESIZE_CUBIC, bool useARB = false);
	void loadTexture(std::string path, bool withMipMaps);
	int getID(){return ID;}

	void update();

	// Applies to future requests. Empty directory or zero bytes disables the cache.
	void setMipmapCache(const std::string & directory, uint64_t maxBytes);

	// Future loads start drawing at the mip whose longer edge is closest to pixels.
	// A nonpositive size restores the default trigger after three complete mipmaps.
	void setFirstDrawableMipSize(int pixels){ firstDrawableMipSize = pixels; }

	// Target this many bytes per full-width upload strip, with a minimum of one row.
	void setBytesPerLoop(size_t bytes){bytesPerLoop = std::max(size_t(1), bytes);}

	//how much time do you want ofxProgressiveTextureLoad to spend uploading data to the GPU per frame
	void setTargetTimePerFrame(float ms){maxTimeTakenPerFrame = ms;}

	//in mipmap levels. used to tweak which mipmap to use; helps make mipmaps sharper or blurrier.
	//0 is neutral; negative is lower mipmaps (sharper), positive is higher mipmaps (blurrier)
	void setTexLodBias(float bias){texLodBias = bias;}
	bool isReadyToDrawWhileLoading();

	bool hasBeenAskedToCancelLoad(){ return cancelAsap; }

	float getTimeSpentLastFrame(){ return lastFrameTime;} //in ms!
	void setVerbose(bool v){verbose = v;}
	bool canBeDeleted(){return readyForDeletion;}
	bool isBusy(){return !readyForDeletion && (useOnlyOnce || state != IDLE);}
	bool isUploadingTextures(){return state == LOADING_TEX || state == LOADING_MIP_MAPS || state == ALLOC_TEXTURE; }
	
	std::string getStateString();
	bool isDoingWorkInThread();

	// Cancellation may leave a partial upload. Wait for textureReady before clearing the texture.
	void stopLoadingAsap();

	void draw(int, int, bool debugImages = false); //for debug purposes!

	struct ProgressiveTextureLoadEvent{
		bool							ok; //used to be "loaded"
											//a load canceled tex will return an "ok" in the event !

		bool							fullyLoaded;
		bool							readyToDraw;
		bool							canceledLoad;

		ofxProgressiveTextureLoad*		who;
		ofTexture*						tex;
		std::string							texturePath;
		float 							elapsedTime;

		ProgressiveTextureLoadEvent(){
			ok = true;
			canceledLoad = false;
			who = NULL;
		}
	};

	ofEvent<ProgressiveTextureLoadEvent>	textureReady; //will notify when texture is fully loaded, or failed to load
	ofEvent<ProgressiveTextureLoadEvent>	textureDrawable; //will notfy when texture is drawable,
											//it will begin drawing in low res, and progressivelly improve!
	
	static int getNumInstancesCreated(){return numInstancesCreated;}
	static int getNumInstances(){return numInstances;}
	static float getNumMbLoaded(){return numMbLoaded;}

private:

	enum State{
				IDLE,
				LOADING_PIXELS,
				LOADING_FAILED,
				RESIZING_FOR_MIPMAPS,
				ALLOC_TEXTURE,
				LOADING_TEX,
				LOADING_MIP_MAPS
			};

	struct dataTypeConfig{
		GLuint glFormat;
		int numBytesPerPix;
	};


	std::atomic<State> state;
	int firstDrawableMipSize = 0;
	std::string cacheDirectory;
	uint64_t cacheBudget = 0;
	int requestFirstDrawableMipSize = 0;
	int previewMip = -1;
	std::string requestDirectory;
	uint64_t requestBudget = 0;
	dataTypeConfig		config;
	ofTexture			*texture;

	uint64_t			timer; //TODO drop this in OF 0.9, timings will be more accurate in windows

	// speed params
	static constexpr size_t defaultBytesPerLoop = 256 * 1024;
	size_t				bytesPerLoop;
	float 				maxTimeTakenPerFrame; //ms to spend loading tex data on a single frame
	float				texLodBias;

	int 				loadedScanLinesSoFar;

	bool 				verbose = false;

	std::string			imagePath;
	bool 				createMipMaps = false;
	bool				useARB;
	bool 				pendingNotification = false;

	bool 				mipMapLevelLoaded;
	int					currentMipMapLevel;
	bool				mipMapLevelAllocPending = false;

	int 				resizeQuality;
	float 				startTime = 0;
	float 				totalLoadTime;
	float				lastFrameTime;

	bool				notifiedReadyToDraw = false;

	std::atomic<bool> cancelAsap{false};

	bool 				isSetup;


	struct Pyramid;
	std::shared_ptr<Pyramid> published; // Atomic handoff from the worker.
	std::shared_ptr<Pyramid> uploading; // Main thread only.

	void threadedFunction() override;
	void wrapUp();
	bool loadPixels(ofPixels & pixels);
	bool resizeImageForMipMaps(Pyramid & pyramid);
	void updateUntil(uint64_t deadline); //queue shares one absolute deadline across loaders
	bool progressiveTextureUpload(int mipmapLevel, uint64_t deadline);

	void setState(State newState);

	int					ID;
	static int			numInstancesCreated;
	static int			numInstances;
	static float		numMbLoaded;
	bool				readyForDeletion;

	bool				useOnlyOnce;

	//to be called only by ProgressiveTextureLoadQueue
	void setWillBeUsedOnlyOnce(bool b){ useOnlyOnce = b; };


};

