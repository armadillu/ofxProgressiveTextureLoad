//
//  ofxProgressiveTextureLoad.cpp
//  BaseApp
//
//  Created by Oriol Ferrer Mesiˆ on 16/09/14.
//
//

#include "ofxProgressiveTextureLoad.h"

#if !defined(TARGET_OPENGLES) && !defined(OF_USE_EXPERIMENTAL_FS) && (__cplusplus >= 201703L || (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L))
#define OFX_PTL_DISK_CACHE
#include "MipmapCache.h"
#endif

#ifdef USE_OFX_TURBOJPEG
#include "ofxTurboJpeg.h"
#endif

#define STBIRDEF static inline
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "../libs/stb/stb_image_resize2.h"

using namespace std;

struct ofxProgressiveTextureLoad::Pyramid{
	int width, height;
	std::vector<std::shared_ptr<const ofPixels>> levels;
	// Once published, the vector never changes size. The worker fills each slot
	// exactly once, then lowers this index to make the completed pixels visible.
	std::atomic<int> firstAvailable{0};

	Pyramid(int w, int h, int count): width(w), height(h), levels(count){}
};

static int closestPreviewMip(int width, int height, int longEdge){
	if(longEdge <= 0) return -1;

	// Match integer mip dimensions. On a tie keep the higher resolution.
	int edge = std::max(width, height);
	int mip = 0;
	while(edge > 1 && std::abs(edge / 2 - longEdge) < std::abs(edge - longEdge)){
		edge /= 2;
		++mip;
	}
	return mip;
}

int ofxProgressiveTextureLoad::numInstancesCreated = 0;
int ofxProgressiveTextureLoad::numInstances = 0;
float ofxProgressiveTextureLoad::numMbLoaded = 0;

ofxProgressiveTextureLoad::ofxProgressiveTextureLoad(){

	bytesPerLoop = defaultBytesPerLoop;
	maxTimeTakenPerFrame = 6.0; //ms
	currentMipMapLevel = 0;
	state = IDLE;
	lastFrameTime = 0.0f;
	texLodBias = -0.5;
	texture = NULL;
	ID = numInstancesCreated;
	numInstancesCreated++;
	numInstances++;
	isSetup = false;
	cancelAsap = false;
	readyForDeletion = false;
	useOnlyOnce = false;
}

ofxProgressiveTextureLoad::~ofxProgressiveTextureLoad(){
	cancelAsap = true;
	waitForThread();
	numInstances--;
}

void ofxProgressiveTextureLoad::setup(ofTexture* tex, int resizeQuality_, bool useARB_){

	if(state != IDLE){
		ofLogError("ofxProgressiveTextureLoad") << "Cannot change setup while loading " << imagePath;
		return;
	}
	resizeQuality = resizeQuality_;
	texture = tex;
	isSetup = true;
	useARB = useARB_;
}

void ofxProgressiveTextureLoad::setMipmapCache(const std::string & directory, uint64_t maxBytes){
	cacheDirectory = directory;
	cacheBudget = maxBytes;
}

void ofxProgressiveTextureLoad::loadTexture(string path, bool withMipMaps){

	if(state != IDLE || (useOnlyOnce && readyForDeletion)){
		ofLogError("ofxProgressiveTextureLoad") << "Cannot start another load: " << path;
		return;
	}

	published.reset();
	uploading.reset();
	requestFirstDrawableMipSize = firstDrawableMipSize;
	requestDirectory = cacheDirectory;
	requestBudget = cacheBudget;
	cancelAsap = false;
	readyForDeletion = false;
	notifiedReadyToDraw = false;
	mipMapLevelAllocPending = false;
	mipMapLevelLoaded = false;
	currentMipMapLevel = 0;
	lastFrameTime = 0;
	startTime = ofGetElapsedTimef();
	createMipMaps = withMipMaps;
	#ifdef TARGET_OPENGLES
	createMipMaps = false;
	#endif
	pendingNotification = false;
	loadedScanLinesSoFar = 0;
	imagePath = path;
	if(!texture){
		ofLogError("ofxProgressiveTextureLoad") << "Missing target texture for " << path;
		setState(LOADING_FAILED);
		return;
	}
	if(useARB && createMipMaps){
		ofLogWarning("ofxProgressiveTextureLoad") << "Loading " << path << " without mipmaps for an ARB texture";
		createMipMaps = false;
	}
	setState(LOADING_PIXELS);
	if(!startThread()) setState(LOADING_FAILED);
}


#if defined(USE_OFX_TURBOJPEG) || defined(OFX_PTL_DISK_CACHE)
namespace {
bool usesTurboJpeg(const std::string & path){
	#ifdef USE_OFX_TURBOJPEG
	if(path.find("://") == string::npos){
		const auto ext = ofToLower(ofFilePath::getFileExt(path));
		return ext == "jpg" || ext == "jpeg" || ext == "jpe" || ext == "jfif";
	}
	#endif
	return false;
}
}
#endif

bool ofxProgressiveTextureLoad::loadPixels(ofPixels & pixels){
	#ifdef OFX_PTL_CACHE_TEST
	extern void beforeTextureDecode(const std::string &);
	beforeTextureDecode(imagePath);
	#endif
	#ifdef USE_OFX_TURBOJPEG
	if(usesTurboJpeg(imagePath)){
		auto buffer = ofBufferFromFile(imagePath, true);
		if(cancelAsap || buffer.size() == 0) return false;
		ofxTurboJpeg jpeg;
		if(jpeg.load(pixels, buffer)) return true;
		if(cancelAsap) return false;

		ofLogWarning("ofxProgressiveTextureLoad") << "TurboJPEG could not decode " << imagePath << ", retrying with ofLoadImage";
		return ofLoadImage(pixels, buffer);
	}
	#endif
	return ofLoadImage(pixels, imagePath);
}

void ofxProgressiveTextureLoad::threadedFunction(){

	#ifdef TARGET_WIN32
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
	#elif defined(TARGET_LINUX)
	pthread_setname_np(pthread_self(), "ofxProgressiveTextureLoad");
	#else
	pthread_setname_np("ofxProgressiveTextureLoad");
	#endif

	if(cancelAsap) return;
	shared_ptr<Pyramid> preview;
	#ifdef OFX_PTL_DISK_CACHE
	MipmapCache::Entry entry{};
	bool hit = false;
	if(createMipMaps && requestBudget && !requestDirectory.empty() && imagePath.find("://") == string::npos){
		try{
			entry = MipmapCache::identify(imagePath, requestDirectory, requestBudget, resizeQuality, usesTurboJpeg(imagePath));
			if(!entry.file.empty()){
				auto result = MipmapCache::read(entry, cancelAsap, [&](int w, int h, int level, shared_ptr<const ofPixels> pixels){
					const bool first = !preview;
					if(first) preview = make_shared<Pyramid>(w, h, level + 1);
					preview->levels[level] = std::move(pixels);
					preview->firstAvailable = level;
					if(first) atomic_store(&published, preview);
				});
				hit = result == MipmapCache::Result::Hit;
				if(hit) MipmapCache::writer().enqueue(entry, {});
				if(result == MipmapCache::Result::Invalid){
					ofLogWarning("ofxProgressiveTextureLoad") << "Invalid mipmap cache, rebuilding " << entry.file;
				}
			}
		}catch(const std::exception & e){
			ofLogWarning("ofxProgressiveTextureLoad") << "Cache unavailable for " << imagePath << ": " << e.what();
		}
		if(cancelAsap) return;
	}
	#endif

	auto original = make_shared<ofPixels>();
	auto & imagePixels = *original;
	#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
	TS_START_NIF("loadPix " + ofToString(ID));
	#endif
	const bool loaded = loadPixels(imagePixels);
	#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
	TS_STOP_NIF("loadPix " + ofToString(ID));
	#endif
	if(cancelAsap) return;
	if(!loaded || !imagePixels.isAllocated()){
		ofLogError("ofxProgressiveTextureLoad") << "Image loading failed: " << imagePath;
		return;
	}

	const int width = imagePixels.getWidth(), height = imagePixels.getHeight();
	const auto type = imagePixels.getImageType();
	if(type != OF_IMAGE_COLOR && type != OF_IMAGE_COLOR_ALPHA && type != OF_IMAGE_GRAYSCALE){
		ofLogError("ofxProgressiveTextureLoad") << "Unsupported pixel format: " << imagePath;
		return;
	}

	#ifdef OFX_PTL_DISK_CACHE
	if(!entry.file.empty() && !entry.unchanged()) entry = {};
	const bool matches = preview && !entry.file.empty() && preview->width == width && preview->height == height &&
		preview->levels.back()->getImageType() == type;
	if(hit && matches){
		preview->levels[0] = original;
		preview->firstAvailable = 0;
		return;
	}
	#endif

	auto pyramid = make_shared<Pyramid>(width, height, 1);
	pyramid->levels[0] = original;
	if(createMipMaps){
		if(!preview) state = RESIZING_FOR_MIPMAPS;
		#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
		TS_START_NIF("resizeImageForMipMaps " + ofToString(ID));
		#endif
		const bool resized = resizeImageForMipMaps(*pyramid);
		#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
		TS_STOP_NIF("resizeImageForMipMaps " + ofToString(ID));
		#endif
		if(!resized || cancelAsap) return;
	}

	#ifdef OFX_PTL_DISK_CACHE
	if(matches){
		// A later level was corrupt. Keep already verified levels drawable.
		for(int i = preview->firstAvailable - 1; i >= 0; --i) preview->levels[i] = pyramid->levels[i];
		preview->firstAvailable = 0;
	}
	if(!entry.file.empty()){
		try{
			MipmapCache::writer().enqueue(entry, pyramid->levels);
		}catch(const std::exception & e){
			ofLogWarning("ofxProgressiveTextureLoad") << "Cannot queue mipmaps for " << imagePath << ": " << e.what();
		}
	}
	if(matches) return;
	#endif
	atomic_store(&published, pyramid);
}

bool ofxProgressiveTextureLoad::isDoingWorkInThread(){
	return isRunning();
}

bool ofxProgressiveTextureLoad::resizeImageForMipMaps(Pyramid & pyramid){
	stbir_filter filter;
	switch(resizeQuality){
		case RESIZE_NEAREST:  filter = STBIR_FILTER_POINT_SAMPLE; break;
		case RESIZE_LINEAR:   filter = STBIR_FILTER_TRIANGLE; break;
		case RESIZE_CUBIC:    filter = STBIR_FILTER_CATMULLROM; break;
		case RESIZE_AREA:     filter = STBIR_FILTER_BOX; break;
		case RESIZE_LANCZOS4: filter = STBIR_FILTER_LANCZOS4; break;
		default:
			ofLogError("ofxProgressiveTextureLoad") << "Unsupported resize quality " << resizeQuality << " for " << imagePath;
			return false;
	}

	// Filter RGBA channels independently, as in the original loader.
	const auto channels = pyramid.levels.front()->getNumChannels();
	const auto layout = channels == 4 ? STBIR_4CHANNEL : channels == 3 ? STBIR_RGB : STBIR_1CHANNEL;
	while(pyramid.levels.back()->getWidth() > 1 || pyramid.levels.back()->getHeight() > 1){
		if(cancelAsap) return false;

		const auto & previous = *pyramid.levels.back();
		const int width = std::max(1, int(previous.getWidth() / 2));
		const int height = std::max(1, int(previous.getHeight() / 2));
		auto next = make_shared<ofPixels>();
		auto & pixels = *next;
		pixels.allocate(width, height, channels);
		if(!pixels.isAllocated() ||
		   !stbir_resize(previous.getData(), previous.getWidth(), previous.getHeight(), previous.getBytesStride(),
						 pixels.getData(), width, height, pixels.getBytesStride(),
						 layout, STBIR_TYPE_UINT8, STBIR_EDGE_CLAMP, filter)){
			ofLogError("ofxProgressiveTextureLoad") << "Failed to resize " << imagePath << " to " << width << "x" << height;
			return false;
		}
		pyramid.levels.push_back(std::move(next));
	}
	return true;
}

bool ofxProgressiveTextureLoad::isReadyToDrawWhileLoading(){
	return state == LOADING_MIP_MAPS && notifiedReadyToDraw;
}

void ofxProgressiveTextureLoad::setState(State newState){
	state = newState;
	if(newState == LOADING_FAILED){
		pendingNotification = true;
	}
}

void ofxProgressiveTextureLoad::update(){
	const uint64_t start = ofGetElapsedTimeMicros();
	updateUntil(start + static_cast<uint64_t>(std::max(0.0f, maxTimeTakenPerFrame) * 1000.0f));
}

void ofxProgressiveTextureLoad::updateUntil(uint64_t deadline){

	lastFrameTime = 0.0f;
	if(readyForDeletion) return;
	const uint64_t updateStart = ofGetElapsedTimeMicros();
	const bool running = isRunning();
	if(!running && getThread().joinable()) waitForThread();
	if(cancelAsap){
		if(running) return;
		setState(IDLE);
	}else if(state != IDLE && state != LOADING_FAILED){
		auto available = atomic_load(&published);
		if(!running && (!available || available->firstAvailable != 0)){
			setState(LOADING_FAILED);
		}else if(!available || (running && !createMipMaps)){
			return;
		}else if(available != uploading){
			uploading = std::move(available);
			loadedScanLinesSoFar = 0;
			setState(ALLOC_TEXTURE);
		}
	}

	#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
	TS_START_ACC("ProgTexLoad u");
	#endif

	switch (state) {

		case IDLE:{
			if(cancelAsap) wrapUp();
		}break;

		case ALLOC_TEXTURE:{
			if(ofGetElapsedTimeMicros() >= deadline) break;
			// The smallest level has the same pixel format as the still-decoding original.
			const auto & imagePixels = *uploading->levels.back();
			switch(imagePixels.getImageType()){
				case OF_IMAGE_COLOR: config = {GL_RGB, 3}; break;
				case OF_IMAGE_COLOR_ALPHA: config = {GL_RGBA, 4}; break;
				default: config = {static_cast<GLuint>(ofGetGlFormat(imagePixels)), 1}; break;
			}
			texture->clear();
			const int newW = uploading->width, newH = uploading->height;
			texture->allocate(newW, newH,
							  ofGetGlInternalFormat(imagePixels),
							  useARB, //arb! no arb when creating mipmaps
							  ofGetGlFormat(imagePixels),
							  ofGetGlType(imagePixels)
							  );

			#ifndef TARGET_OPENGLES
			if(config.glFormat == GL_RED) texture->setRGToRGBASwizzles(true);
			#endif
			//setup OF texture sizes!
			texture->texData.width = newW;
			texture->texData.height = newH;
			#ifndef TARGET_OPENGLES
			if(texture->texData.textureTarget == GL_TEXTURE_RECTANGLE_ARB){
				texture->texData.tex_t = newW;
				texture->texData.tex_u = newH;
			}else{
				if(createMipMaps){
					texture->texData.tex_t = 1;
					texture->texData.tex_u = 1;
				}else{
					texture->texData.tex_t = newW / (float)ofNextPow2(newW);
					texture->texData.tex_u = newH / (float)ofNextPow2(newH);
				}
			}
			#else
			texture->texData.tex_t = newW / (float)ofNextPow2(newW);
			texture->texData.tex_u = newH / (float)ofNextPow2(newH);
			#endif
			texture->texData.tex_w = newW;
			texture->texData.tex_h = newH;

			mipMapLevelLoaded = false;
			if(createMipMaps){
				currentMipMapLevel = uploading->levels.size() - 1; //start by loading the smallest image (deepest mipmap)
				previewMip = closestPreviewMip(newW, newH, requestFirstDrawableMipSize);
				setState(LOADING_MIP_MAPS);
				mipMapLevelAllocPending = true; //otherwise we dont alloc space for the 1st mipmap level, and we get GL_INVALID_OPERATION
				#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
				TS_START_NIF("upload mipmaps " + ofToString(ID));
				#endif
			}else{
				currentMipMapLevel = 0;
				setState(LOADING_TEX);
			}
		}break;

		case LOADING_TEX:{
			progressiveTextureUpload(currentMipMapLevel, deadline);
			if (mipMapLevelLoaded){
				texture->setTextureMinMagFilter(GL_LINEAR, GL_LINEAR);
				wrapUp();
			}
		}break;

		case LOADING_MIP_MAPS:{
			bool wrappingUp = false;
			bool canGoOn = ofGetElapsedTimeMicros() < deadline;
			while(canGoOn && !wrappingUp){
				if (mipMapLevelLoaded){
					#ifndef TARGET_OPENGLES
					texture->bind();
					glTexParameteri(texture->texData.textureTarget, GL_TEXTURE_BASE_LEVEL, currentMipMapLevel);
					glTexParameteri(texture->texData.textureTarget, GL_TEXTURE_MAX_LEVEL, uploading->levels.size() - 1  );
					#endif
					int mipmapsLoaded = uploading->levels.size() - currentMipMapLevel;
					const bool drawable = previewMip >= 0 ? currentMipMapLevel <= previewMip : mipmapsLoaded >= 3;
					if(!notifiedReadyToDraw && drawable){
						notifiedReadyToDraw = true;
						ProgressiveTextureLoadEvent ev;
						ev.ok = true;
						ev.fullyLoaded = false;
						ev.readyToDraw = true;
						ev.who = this;
						ev.tex = texture;
						ev.elapsedTime = ofGetElapsedTimef() - startTime;
						ev.texturePath = imagePath;
						ofNotifyEvent(textureDrawable, ev, this);
						#ifndef TARGET_OPENGLES
						glTexParameteri(texture->texData.textureTarget, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
						glTexParameteri(texture->texData.textureTarget, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
						#endif
						if(verbose) ofLogNotice("ofxProgressiveTextureLoad") << "Texture Ready To Draw! Time So far: " << ofGetElapsedTimef() - startTime << "sec";
					}
					#ifndef TARGET_OPENGLES
					if (mipmapsLoaded >= 4){
						glTexParameterf(texture->texData.textureTarget, GL_TEXTURE_LOD_BIAS, texLodBias);
					}

					texture->unbind();
					#endif

					if(cancelAsap){
						if(!running) wrapUp();
						break;
					}
					mipMapLevelLoaded = false;
					mipMapLevelAllocPending = true;
					if(verbose) ofLogNotice("ofxProgressiveTextureLoad") << "Mipmap Level " << currentMipMapLevel << " fully Loaded!!";

					if (currentMipMapLevel == 0){ //all mipmaps loaded! done!
						wrappingUp = true;
						wrapUp();
						#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
						TS_STOP_NIF("upload mipmaps " + ofToString(ID));
						#endif
						setState(IDLE);
					}else{
						--currentMipMapLevel;
						// Give draw() a chance to sample each requested level before advancing.
						if(previewMip >= 0 && drawable) break;
					}

				}
				if(!wrappingUp){
					// No GL calls for incomplete levels. Level zero also requires a joined worker.
					if(currentMipMapLevel < uploading->firstAvailable || (currentMipMapLevel == 0 && running)) break;
					canGoOn = progressiveTextureUpload(currentMipMapLevel, deadline);
				}
			}
		}break;

		default: break;
	}

	// Include allocation, binding, mip transitions and callbacks in wall-clock accounting.
	if(pendingNotification){

		pendingNotification = false;
		ProgressiveTextureLoadEvent ev;
		ev.canceledLoad = cancelAsap;
		ev.ok = state != LOADING_FAILED;
		ev.fullyLoaded = ev.ok && !ev.canceledLoad;
		ev.readyToDraw = ev.fullyLoaded;
		ev.who = this;
		ev.tex = texture;
		if(ev.fullyLoaded){
			float thisTex = ev.tex->getWidth() * ev.tex->getHeight() * config.numBytesPerPix / float(1024 * 1024);
			if(createMipMaps) thisTex *= 1.33f;
			numMbLoaded += thisTex;
		}
		ev.elapsedTime = ofGetElapsedTimef() - startTime;
		ev.texturePath = imagePath;
		published.reset();
		uploading.reset();
		setState(IDLE);
		// A standalone listener may start a new load during the callback.
		readyForDeletion = true;
		ofNotifyEvent(textureReady, ev, this);
	}
	#ifdef OFX_PROG_TEX_LOADER_MEASURE_TIMINGS
	TS_STOP_ACC("ProgTexLoad u");
	#endif
	lastFrameTime = (ofGetElapsedTimeMicros() - updateStart) / 1000.0f;
}

void ofxProgressiveTextureLoad::wrapUp(){
	pendingNotification = true;
	totalLoadTime = ofGetElapsedTimef() - startTime;
	if(verbose) ofLogNotice("ofxProgressiveTextureLoad") << "Total Time: " << totalLoadTime << "sec";
}


bool ofxProgressiveTextureLoad::progressiveTextureUpload(int mipmapLevel, uint64_t deadline){
	// Do not start GL work once another loader has consumed the shared budget.
	if(ofGetElapsedTimeMicros() >= deadline) return false;
	const uint64_t uploadStart = ofGetElapsedTimeMicros();

	GLuint glFormat = config.glFormat;
	GLuint glPixelType = GL_UNSIGNED_BYTE;

	if(!ofIsGLProgrammableRenderer()) glEnable(texture->texData.textureTarget);
	glBindTexture(texture->texData.textureTarget, texture->texData.textureID);
	//texture->bind();

	const ofPixels * pix = uploading->levels[mipmapLevel].get();
	int scanlinesLoadedThisFrame = 0;
	int loops = 0;

	const size_t bytesPerRow = pix->getBytesStride();
	const size_t rowsPerBatch = std::max(size_t(1), bytesPerLoop / bytesPerRow);
	ofSetPixelStoreiAlignment(GL_UNPACK_ALIGNMENT, bytesPerRow);

	while (ofGetElapsedTimeMicros() < deadline && loadedScanLinesSoFar < pix->getHeight()) {

		uint64_t time = ofGetElapsedTimeMicros();
		const unsigned char * data = pix->getData() + bytesPerRow * loadedScanLinesSoFar;

		int numLinesToLoadThisLoop = pix->getHeight() - loadedScanLinesSoFar;
		numLinesToLoadThisLoop = static_cast<int>(std::min(
			static_cast<size_t>(numLinesToLoadThisLoop), rowsPerBatch));

		if (mipMapLevelAllocPending && mipmapLevel != 0) { //level 0 mipmap is already allocated!

			//if (verbose) ofLogNotice() << "loop  " << loops;
			mipMapLevelAllocPending = false;

			if (verbose) ofLogNotice("ofxProgressiveTextureLoad") << "tex " << texture->texData.textureTarget << " allocating mipmap level " << mipmapLevel << " [" << pix->getWidth() << "x" << numLinesToLoadThisLoop << "]";
			glTexImage2D(texture->texData.textureTarget,	//target
							mipmapLevel,						//mipmap level
							#if OF_VERSION_MINOR < 9
							texture->texData.glTypeInternal,	//internal format
							#else
							texture->texData.glInternalFormat,	//internal format
							#endif
							pix->getWidth(),					//w
							pix->getHeight(),					//h
							0,									//border
							glFormat,							//format
							glPixelType,						//type
							0 );								//pixels


		}

		// Allocation may itself stall; postpone the upload if it consumed the budget.
		if(ofGetElapsedTimeMicros() >= deadline) break;

		#ifdef TARGET_WIN32
		if (pix->getWidth() > 1 || pix->getHeight() > 1) { // Legacy ATI driver workaround for 1x1 texture levels.
		#else
		{
		#endif
			if(verbose){
				ofLogWarning("ofxProgressiveTextureLoad") << "tex " << texture->texData.textureTarget << " loading mipmap level " << mipmapLevel << " [" << pix->getWidth() << "x" << numLinesToLoadThisLoop << "]";
			}
			glTexSubImage2D(texture->texData.textureTarget,	//target
							mipmapLevel,					//mipmap level
							0,								//x offset
							loadedScanLinesSoFar,			//y offset
							pix->getWidth(),				//width
							numLinesToLoadThisLoop,			//height: full-width strip
							glFormat,						//format
							glPixelType,					//type
							data							//pixels
							);
		}
		loadedScanLinesSoFar += numLinesToLoadThisLoop;
		scanlinesLoadedThisFrame += numLinesToLoadThisLoop;
		uint64_t thisTime = ofGetElapsedTimeMicros() - time;
		if(verbose) ofLogNotice("ofxProgressiveTextureLoad") << "loop " << loops << " loaded " << numLinesToLoadThisLoop << " lines and took " << thisTime / 1000.0f << " ms";
		loops++;
	}
	if(verbose) ofLogNotice("ofxProgressiveTextureLoad") << "mipmapLevel " << mipmapLevel << " spent " << (ofGetElapsedTimeMicros() - uploadStart) / 1000.0f << " ms and loaded " << scanlinesLoadedThisFrame << " lines across " << loops << " loops";

	if (loadedScanLinesSoFar >= pix->getHeight()){ //done!
		mipMapLevelLoaded = true;
		loadedScanLinesSoFar = 0;
	}

	if(!ofIsGLProgrammableRenderer()) glDisable(texture->texData.textureTarget);
	glBindTexture(texture->texData.textureTarget, 0);
	return ofGetElapsedTimeMicros() < deadline;
}


void ofxProgressiveTextureLoad::draw(int x, int y, bool debugImages){

	if(readyForDeletion && useOnlyOnce) return;

	if(texture && debugImages){
		if(isReadyToDrawWhileLoading() || state == IDLE ){
			ofSetColor(255);
			float ar = texture->getWidth() / float(texture->getHeight());
			float xx = (texture->getWidth() - ofGetWidth()) * (ofGetMouseX() / float(ofGetWidth()));
			float yy = (texture->getHeight() - ofGetHeight()) * (ofGetMouseY() / float(ofGetHeight()));
			texture->draw(-xx, -yy);
			texture->draw(0,
						  0,
						  ofClamp(ofGetMouseX(), 10, 300),
						  ofClamp(ofGetMouseY(), 10, 300 / ar)
						  );
		}
	}

	string msg;
	switch (state) {
		case IDLE:
			ofDrawBitmapString("ofxProgressiveTextureLoad IDLE", x, y);
			break;

		case LOADING_PIXELS:
			ofDrawBitmapString("ofxProgressiveTextureLoad LOADING_PIXELS", x, y);
			break;

		case RESIZING_FOR_MIPMAPS:
			msg = "ofxProgressiveTextureLoad RESIZING_FOR_MIPMAPS\n";
			msg += "currentMipMap: " + ofToString(currentMipMapLevel);
			ofDrawBitmapString(msg, x, y);
			break;

		case ALLOC_TEXTURE:
			ofDrawBitmapString("ofxProgressiveTextureLoad ALLOC_TEXTURE", x, y);
			break;

		case LOADING_TEX:{
			msg = "ofxProgressiveTextureLoad LOADING_TEX\n";
			float percent = 100.0f * loadedScanLinesSoFar / uploading->height;
			msg += "loaded: " + ofToString(percent,1) + "%";
			ofDrawBitmapString(msg, x, y);
		}break;

		case LOADING_MIP_MAPS:{
			msg = "ofxProgressiveTextureLoad LOADING_MIP_MAPS\n";
			msg += "currentMipMap: " + ofToString(currentMipMapLevel);
			float percent = 100.0f * loadedScanLinesSoFar / uploading->height;
			msg += "\nloaded: " + ofToString(percent,1) + "%";
			ofDrawBitmapString(msg, x, y);
		}break;

		default:
			break;
	}
}

void ofxProgressiveTextureLoad::stopLoadingAsap(){
	cancelAsap = true;
}

string ofxProgressiveTextureLoad::getStateString(){
	string msg;
	switch (state) {
		case IDLE: return "IDLE";
		case LOADING_PIXELS: return "LOADING_PIXELS";
		case LOADING_FAILED: return "LOADING_FAILED";
		case RESIZING_FOR_MIPMAPS: return "RESIZING_FOR_MIPMAPS";
		case ALLOC_TEXTURE: return "ALLOC_TEXTURE";
		case LOADING_TEX:{
			msg += "LOADING_TEX (";
			float percent = 100.0f * loadedScanLinesSoFar / uploading->height;
			msg += ofToString(percent,1) + "% loaded) " + (cancelAsap  ? " canceling!" : "");
			return msg;
		}
		case LOADING_MIP_MAPS:{
			msg += "LOADING_MIP_MAPS (mipMap: " + ofToString(currentMipMapLevel);
			float percent = 100.0f * loadedScanLinesSoFar / std::max(1, uploading->height >> currentMipMapLevel);
			msg += " " +ofToString(percent,1) + "%)" + (cancelAsap  ? " canceling! " : "");
			return msg;
		}
	}
	return "";
}

