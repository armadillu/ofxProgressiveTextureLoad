#pragma once

// Private implementation, included only by ofxProgressiveTextureLoad.cpp.
#include "ofMain.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>

namespace {
namespace MipmapCache {
namespace fs = std::filesystem;
using Levels = std::vector<std::shared_ptr<const ofPixels>>;

// Little-endian 64-bit fields: magic/version, source key, width, height, channels,
// count, then (offset, byte count, checksum) smallest first, then header checksum.
constexpr uint64_t version = 0x014d4c545058464fULL;
constexpr uint64_t maxPendingBytes = 128ULL << 20;
constexpr int maxLevel = 15;
constexpr int maxDimension = 1 << maxLevel;
constexpr size_t prefixSize = 6 * 8;

uint64_t checksum(const unsigned char * bytes, size_t count){
	uint64_t hash = 14695981039346656037ULL;
	for(size_t i = 0; i < count; ++i) hash = (hash ^ bytes[i]) * 1099511628211ULL;
	return hash;
}

struct Entry{
	fs::path source, file;
	uintmax_t size;
	fs::file_time_type modified;
	uint64_t key, budget;

	bool unchanged() const {
		std::error_code error;
		return fs::file_size(source, error) == size && !error &&
			   fs::last_write_time(source, error) == modified && !error;
	}
};

Entry identify(const std::string & path, const std::string & directory, uint64_t budget,
			   int filter, bool turbo){
	Entry entry{};
	entry.source = fs::absolute(ofToDataPath(path, true)).lexically_normal();
	if(!fs::is_regular_file(entry.source)) return {};
	entry.size = fs::file_size(entry.source);
	entry.modified = fs::last_write_time(entry.source);
	entry.budget = budget;
	auto identity = std::to_string(version) + ":" + std::to_string(filter) + ":" +
		std::to_string(turbo) + ":" + std::to_string(entry.size) + ":" +
		std::to_string(static_cast<int64_t>(entry.modified.time_since_epoch().count())) + ":" + entry.source.generic_string();
	entry.key = checksum(reinterpret_cast<const unsigned char *>(identity.data()), identity.size());
	std::ostringstream name;
	name.imbue(std::locale::classic());
	name << "ptl-" << std::hex << std::setfill('0') << std::setw(16) << entry.key << ".mips";
	entry.file = fs::absolute(ofToDataPath(directory, true)).lexically_normal() / name.str();
	return entry;
}

struct Header{
	std::vector<unsigned char> bytes;
	void append(uint64_t value){
		for(int shift = 0; shift < 64; shift += 8) bytes.push_back(value >> shift);
	}
	uint64_t get(size_t field) const {
		uint64_t value = 0;
		for(int i = 7; i >= 0; --i) value = (value << 8) | bytes[field * 8 + i];
		return value;
	}
};

size_t headerSize(size_t count){
	return (7 + count * 3) * 8;
}

enum class Result { Miss, Invalid, Hit, Canceled };

template<class Publish>
Result read(const Entry & entry, const std::atomic<bool> & canceled, Publish publish){
	std::ifstream input(entry.file, std::ios::binary | std::ios::ate);
	if(!input) return Result::Miss;
	const auto length = static_cast<uint64_t>(input.tellg());
	if(length > entry.budget) return Result::Miss;
	if(length > maxPendingBytes) return Result::Invalid;
	input.seekg(0);
	Header header;
	auto & bytes = header.bytes;
	bytes.resize(prefixSize);
	if(!input.read(reinterpret_cast<char *>(bytes.data()), bytes.size())) return Result::Invalid;
	const auto width = header.get(2), height = header.get(3), channels = header.get(4), count = header.get(5);
	if(header.get(0) != version || header.get(1) != entry.key ||
	   !width || width > maxDimension || !height || height > maxDimension ||
	   (channels != 1 && channels != 3 && channels != 4) || !count || count > maxLevel ||
	   (std::max(width, height) >> count) != 1) return Result::Invalid;

	bytes.resize(headerSize(count));
	if(!input.read(reinterpret_cast<char *>(bytes.data() + prefixSize), bytes.size() - prefixSize) ||
	   header.get(6 + count * 3) != checksum(bytes.data(), bytes.size() - 8)) return Result::Invalid;

	uint64_t offset = bytes.size();
	for(int level = count; level > 0; --level){
		const auto field = 6 + (count - level) * 3;
		const auto size = std::max<uint64_t>(1, width >> level) * std::max<uint64_t>(1, height >> level) * channels;
		if(header.get(field) != offset || header.get(field + 1) != size) return Result::Invalid;
		offset += size;
	}
	if(offset != length) return Result::Invalid;

	for(int level = count; level > 0; --level){
		if(canceled) return Result::Canceled;
		auto pixels = std::make_shared<ofPixels>();
		pixels->allocate(std::max<uint64_t>(1, width >> level), std::max<uint64_t>(1, height >> level), channels);
		if(!pixels->isAllocated() || !input.read(reinterpret_cast<char *>(pixels->getData()), pixels->size()) ||
		   checksum(pixels->getData(), pixels->size()) != header.get(8 + (count - level) * 3)) return Result::Invalid;
		publish(width, height, level, std::move(pixels));
	}
	std::error_code ignored;
	fs::last_write_time(entry.file, fs::file_time_type::clock::now(), ignored);
	return Result::Hit;
}

void trim(const fs::path & directory, uint64_t budget){
	struct File{
		fs::path path;
		fs::file_time_type time;
		uintmax_t size;
	};
	std::vector<File> files;
	uintmax_t total = 0;
	for(const auto & item : fs::directory_iterator(directory)){
		const auto name = item.path().filename().string();
		if(name.size() != 25 || name.compare(0, 4, "ptl-") || name.compare(20, 5, ".mips") ||
		   name.find_first_not_of("0123456789abcdef", 4) != 20 || item.is_symlink() || !item.is_regular_file()) continue;
		files.push_back({item.path(), item.last_write_time(), item.file_size()});
		total += files.back().size;
	}
	if(total <= budget) return;
	std::sort(files.begin(), files.end(), [](const File & a, const File & b){ return a.time < b.time; });
	for(const auto & file : files){
		if(total <= budget) break;
		if(fs::remove(file.path)) total -= file.size;
	}
}

struct Job{
	Entry entry;
	int width, height;
	Levels levels; // Excludes level zero. Never retain the full original for the writer.
	uint64_t size;
};

void save(const Job & job){
	const auto & entry = job.entry;
	if(!entry.unchanged()) return;
	Header header;
	header.append(version);
	header.append(entry.key);
	header.append(job.width);
	header.append(job.height);
	header.append(job.levels.front()->getNumChannels());
	header.append(job.levels.size());
	uint64_t offset = headerSize(job.levels.size());
	for(auto it = job.levels.rbegin(); it != job.levels.rend(); ++it){
		header.append(offset);
		header.append((*it)->size());
		header.append(checksum((*it)->getData(), (*it)->size()));
		offset += (*it)->size();
	}
	header.append(checksum(header.bytes.data(), header.bytes.size()));

	fs::create_directories(entry.file.parent_path());
	std::random_device random;
	auto temp = entry.file;
	temp += "." + std::to_string(random()) + "-" + std::to_string(random()) + ".tmp";
	try{
		std::ofstream out;
		out.exceptions(std::ios::badbit | std::ios::failbit);
		out.open(temp, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char *>(header.bytes.data()), header.bytes.size());
		for(auto it = job.levels.rbegin(); it != job.levels.rend(); ++it){
			out.write(reinterpret_cast<const char *>((*it)->getData()), (*it)->size());
		}
		out.close();
		if(entry.unchanged()) fs::rename(temp, entry.file);
		else fs::remove(temp);
	}catch(...){
		std::error_code ignored;
		fs::remove(temp, ignored);
		throw;
	}
}

class Writer{
	std::mutex mutex;
	std::condition_variable wake;
	std::deque<Job> jobs;
	fs::path lastDirectory;
	uint64_t lastBudget = 0;
	std::set<fs::path> pending;
	uint64_t bytes = 0;
	bool stopping = false;
	std::thread worker;

	void run(){
		std::unique_lock<std::mutex> lock(mutex);
		for(;;){
			wake.wait(lock, [&]{ return stopping || !jobs.empty(); });
			if(jobs.empty()) return;
			auto job = std::move(jobs.front());
			jobs.pop_front();
			lock.unlock();
			try{
				if(!job.levels.empty()) save(job);
				const auto directory = job.entry.file.parent_path();
				if(fs::is_directory(directory)) trim(directory, job.entry.budget);
			}catch(const std::exception & e){
				ofLogWarning("ofxProgressiveTextureLoad") << "Cannot cache " << job.entry.file << ": " << e.what();
			}
			lock.lock();
			bytes -= job.size;
			if(job.size) pending.erase(job.entry.file);
		}
	}

public:
	Writer(): worker(&Writer::run, this){}
	~Writer(){
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
		}
		wake.notify_one();
		worker.join();
	}

	// Hits and oversized entries need only an eviction pass when the budget changes.
	void enqueue(const Entry & entry, const Levels & levels){
		if(levels.size() == 1) return;
		uint64_t size = levels.empty() ? 0 : headerSize(levels.size() - 1);
		for(size_t i = 1; i < levels.size(); ++i) size += levels[i]->size();
		const bool write = size && size <= entry.budget && size <= maxPendingBytes &&
			levels.front()->getWidth() <= maxDimension && levels.front()->getHeight() <= maxDimension;
		std::lock_guard<std::mutex> lock(mutex);
		if(jobs.size() >= 8) return;
		if(write){
			if(bytes + size > maxPendingBytes || pending.count(entry.file)) return;
			const auto & original = *levels.front();
			jobs.push_back({entry, int(original.getWidth()), int(original.getHeight()),
							Levels(levels.begin() + 1, levels.end()), size});
			pending.insert(entry.file);
			bytes += size;
		}else{
			if(lastDirectory == entry.file.parent_path() && lastBudget == entry.budget) return;
			jobs.push_back({entry, 0, 0, {}, 0});
		}
		lastDirectory = entry.file.parent_path();
		lastBudget = entry.budget;
		wake.notify_one();
	}
};

Writer & writer(){
	static Writer instance;
	return instance;
}
}
}
