//
//  ProgressiveTextureLoadQueue.h
//  BaseApp
//
//  Created by Oriol Ferrer Mesià on 23/09/14.
//
//

#include "ofMain.h"
#include "ProgressiveTextureLoadQueue.h"
#include <utility>

using namespace std;

ProgressiveTextureLoadQueue* ProgressiveTextureLoadQueue::singleton = NULL;

ProgressiveTextureLoadQueue::ProgressiveTextureLoadQueue(){

	bytesPerLoop = ofxProgressiveTextureLoad::defaultBytesPerLoop;
	maxTimeTakenPerFrame = 1.0; //ms
	texLodBias = -0.5;
	maxRequestsPerFrame = 10;
	maxSimlutaneousThreads = 2;
	ids = 0;
	verbose = false;
	ofAddListener(ofEvents().update, this, &ProgressiveTextureLoadQueue::update, OF_EVENT_ORDER_BEFORE_APP);
}

ofxProgressiveTextureLoad*
ProgressiveTextureLoadQueue::loadTexture(const std::string & path,
										 ofTexture* tex,
										 bool createMipMaps,
										 bool ARB,
										 int resizeQuality,
										 bool highPriority){

	LoadRequest r;
	r.path = path;
	r.withMipMaps = createMipMaps;
	r.loader = new ofxProgressiveTextureLoad();
	r.loader->setWillBeUsedOnlyOnce(true);
	// A pending request can be canceled before loadTexture() ever runs.
	r.loader->imagePath = path;
	r.loader->startTime = ofGetElapsedTimef();
	r.loader->setVerbose(verbose);
	r.loader->setMipmapCache(cacheDirectory, cacheBudget);
	r.loader->setFirstDrawableMipSize(firstDrawableMipSize);
	r.loader->setBytesPerLoop(bytesPerLoop);
	r.loader->setTargetTimePerFrame(maxTimeTakenPerFrame);
	r.loader->setTexLodBias(texLodBias);
	r.loader->setup(tex, resizeQuality, ARB);
	r.ID = ids;
	ids++;

	auto* loader = r.loader;
	if(highPriority)
		pending.insert(pending.begin(), std::move(r));
	else
		pending.push_back(std::move(r));

	return loader;
}

void ProgressiveTextureLoadQueue::setMipmapCache(const std::string & directory, uint64_t maxBytes){
	cacheDirectory = directory;
	cacheBudget = maxBytes;
}

void ProgressiveTextureLoadQueue::setMaxThreads(int numThreads){
	maxSimlutaneousThreads = numThreads;
	if(maxSimlutaneousThreads < 1) maxSimlutaneousThreads = 1; //save dumb developers from themselves
}

void ProgressiveTextureLoadQueue::setNumberSimultaneousLoads(int numThreads){
	setMaxThreads(numThreads);
}

void ProgressiveTextureLoadQueue::setBytesPerLoop(size_t bytes){
	bytesPerLoop = std::max(size_t(1), bytes);
	for(auto & request : current) request.loader->setBytesPerLoop(bytesPerLoop);
	for(auto & request : pending) request.loader->setBytesPerLoop(bytesPerLoop);
}

void ProgressiveTextureLoadQueue::setTargetTimePerFrame(float ms){
	maxTimeTakenPerFrame = ms;
	if(maxTimeTakenPerFrame < 0.01) maxTimeTakenPerFrame = 0.01; //save dumb developers from themselves
}

void ProgressiveTextureLoadQueue::update( ofEventArgs & args ){

	const uint64_t start = ofGetElapsedTimeMicros();
	const uint64_t deadline = start + static_cast<uint64_t>(maxTimeTakenPerFrame * 1000.0f);
	vector<int> indicesToDelete;

	// Visit every loader even after expiry so cancellation and notifications still run.
	for(size_t i = 0; i < current.size(); i++){
		current[i].loader->updateUntil(deadline);
		if(current[i].loader->canBeDeleted()) indicesToDelete.push_back(i);
	}

	//go though expired loaders and delete them
	for(int i = indicesToDelete.size()-1; i >= 0 ; i--){
		int delIndex = indicesToDelete[i];
		delete current[delIndex].loader;
		current.erase(current.begin() + delIndex);
	}

	// Give a different surviving loader first access to next frame's budget.
	if(current.size() > 1) std::rotate(current.begin(), current.begin() + 1, current.end());

	//is there stuff to do?
	int c = 0;

	while(pending.size() && current.size() < maxSimlutaneousThreads && c < maxRequestsPerFrame ){
		// Callbacks may insert a high-priority request at the front of pending.
		auto request = std::move(pending.front());
		pending.erase(pending.begin());
		if(request.loader->hasBeenAskedToCancelLoad()){
			request.loader->update();
			delete request.loader;
			continue;
		}
		current.push_back(std::move(request));
		int indx = current.size()-1;
		current[indx].loader->loadTexture(current[indx].path, current[indx].withMipMaps);
		c++;
	}
}


int ProgressiveTextureLoadQueue::getNumBusy(){
	int n = 0;
	for(size_t i = 0; i < current.size(); i++){
		if(current[i].loader->isBusy()){ //must have finished loading! time to start next one!
			n++;
		}
	}
	for(size_t i = 0; i < pending.size(); i++){
		if(pending[i].loader->isBusy()){ //must have finished loading! time to start next one!
			n++;
		}
	}
	return n;
}

string ProgressiveTextureLoadQueue::getStatsAsText(){

	string msg = "ProgressiveTextureLoadQueue (" + ofToString(ofxProgressiveTextureLoad::getNumInstances()) +
		"/" + ofToString(maxSimlutaneousThreads) +
		")\nTotal Loaded: " + bytesToHumanReadable((uint64_t)(ofxProgressiveTextureLoad::getNumMbLoaded() * 1024.0 * 1024.0), 2) + 
		"\nPending: " + ofToString(pending.size());

	for (size_t i = 0; i < current.size(); i++) {
		msg += "\n   " + ofToString(i) + ": " + current[i].loader->getStateString();
	}
	return msg;
}

void ProgressiveTextureLoadQueue::draw(int x, int y){
	ofDrawBitmapStringHighlight(getStatsAsText(), x, y, ofColor::black, ofColor::limeGreen);
}

string ProgressiveTextureLoadQueue::bytesToHumanReadable(uint64_t bytes, int decimalPrecision) {
	string ret;
	if (bytes < 1024) { //if in bytes range
		ret = ofToString(bytes) + " bytes";
	} else {
		if (bytes < 1048576ul) { //if in kb range
			ret = ofToString(bytes / float(1024), decimalPrecision) + " KB";
		} else {
			if (bytes < 1073741824ull) { //if in Mb range
				ret = ofToString(bytes / float(1048576ul), decimalPrecision) + " MB";
			} else {
				if (bytes < 1099511627776ull) { //if in Mb range
					ret = ofToString(bytes / float(1073741824ull), decimalPrecision) + " GB";
				} else {
					ret = ofToString(bytes / float(1099511627776ull), decimalPrecision) + " TB";
				}
			}
		}
	}
	return ret;
}
