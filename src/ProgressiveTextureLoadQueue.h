//
//  ProgressiveTextureLoadQueue.h
//  BaseApp
//
//  Created by Oriol Ferrer Mesià on 23/09/14.
//
//

#ifndef BaseApp_ProgressiveTextureLoadQueue_h
#define BaseApp_ProgressiveTextureLoadQueue_h

#include "ofxProgressiveTextureLoad.h"

class ProgressiveTextureLoadQueue{

public:

	static inline ProgressiveTextureLoadQueue* instance(){
		if (!singleton){   // Only allow one instance of class to be generated.
			singleton = new ProgressiveTextureLoadQueue();
		}
		return singleton;
	}

	//its your responsibility to add listeners to the returned object (ret)
	//to get notified when the texture is fully/partially loaded with:
	//ofAddListener(ret->textureReady, this, &ofApp::textureReady);
	//ofAddListener(ret->textureDrawable, this, &ofApp::textureDrawable);
	//NOTE that you should do nothing else with the returned (ofxProgressiveTextureLoad*) object
	//dont keep that pointer around, it will become invalid as soon as the texture is fully loaded!
	//its just provided for you to be able to add listeners so you can be notified when tex is loaded
	ofxProgressiveTextureLoad* loadTexture(const std::string & path,
										   ofTexture* tex,
										   bool createMipMaps,
										   bool ARB,
										   int resizeQuality,
										   bool highPriority);


	void draw(int x, int y);
	std::string getStatsAsText();

	void update( ofEventArgs & args ); //dont call it, it happens automatically!

	// Applies to future requests. Empty directory or zero bytes disables the cache.
	void setMipmapCache(const std::string & directory, uint64_t maxBytes);

	// Future loads start drawing at the mip whose longer edge is closest to pixels.
	// A nonpositive size restores the default trigger after three complete mipmaps.
	void setFirstDrawableMipSize(int pixels){ firstDrawableMipSize = pixels; }

	// Target this many bytes per full-width upload strip, with a minimum of one row.
	void setBytesPerLoop(size_t bytes);
	size_t getBytesPerLoop() const { return bytesPerLoop; }

	//how much time do you want ofxProgressiveTextureLoad to spend uploading data to the gpu per frame
	void setTargetTimePerFrame(float ms);
	float getTargetTimePerFrame() const { return maxTimeTakenPerFrame; }

	//how much of the queue can we dispatch per frame
	void setMaximumRequestsPerFrame(int max){maxRequestsPerFrame = max;};
	int getMaximumRequestsPerFrame() const { return maxRequestsPerFrame; }

	//how many textures to load at the same time! (threads)
	OF_DEPRECATED_MSG("Use setMaxThreads() instead.", void setNumberSimultaneousLoads(int numThreads) );
	void setMaxThreads(int numThreads);
	int getMaxThreads() const { return maxSimlutaneousThreads; }

	//in mipmap levels. used to tweak which mipmap to use; helps make mipmaps sharper or blurrier.
	//0 is neutral; negative is lower mipmaps (sharper), positive is higher mipmaps (blurrier)
	void setTexLodBias(float bias){texLodBias = bias;}
	float getTexLodBias() const { return texLodBias; }


	//set debug print logging
	void setVerbose(bool v){verbose = v;}
	bool getVerbose() const { return verbose; }

	int getNumBusy();
	int getNumPendingTextures(){return (int)pending.size() + (int)current.size(); }

	static std::string bytesToHumanReadable(uint64_t bytes, int decimalPrecision);

protected:

	ProgressiveTextureLoadQueue(); //use instance()!

	struct LoadRequest{
		int ID;
		std::string path;
		bool withMipMaps;
		ofxProgressiveTextureLoad * loader;
		LoadRequest(){
			loader = NULL;
		}
	};


	static ProgressiveTextureLoadQueue*		singleton;

	// queues //

	std::vector<LoadRequest> 					pending;
	std::vector<LoadRequest>					current;

	// params //

	int firstDrawableMipSize = 0;
	std::string cacheDirectory;
	uint64_t cacheBudget = 0;

	int 				maxSimlutaneousThreads;
	size_t				bytesPerLoop;
	float 				maxTimeTakenPerFrame; //ms to spend loading tex data on a single frame
	int					maxRequestsPerFrame;
	float				texLodBias;
	int					ids;
	bool				verbose;

};

#endif
