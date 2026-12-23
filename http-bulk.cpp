#include <HalonMTA.h>
#include <string>
#include <thread>
#include <queue>
#include <mutex>
#include <curl/curl.h>
#include <syslog.h>
#include <memory.h>
#include <condition_variable>
#include <jlog.h>
#include <memory>
#include <map>
#include <atomic>
#include <stdexcept>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>

// Halon > 6.1 is linked against libcurl with this feature
#ifndef CURLOPT_AWS_SIGV4
#define CURLOPT_AWS_SIGV4 (CURLoption)(CURLOPTTYPE_STRINGPOINT + 305)
#endif

enum format_t
{
	F_NDJSON,
	F_JSONARRAY,
	F_CUSTOM
};

enum runstate_t
{
	RS_STARTED,
	RS_STOPPING,
	RS_STOPPED,
};

struct bulkQueue
{
	std::atomic<size_t> http_requests_sent{0};
	std::atomic<size_t> http_requests_failed{0};
	std::atomic<size_t> http_item_sent{0};
	bool http_working = false;
	std::chrono::steady_clock::time_point http_last_request_ts;

	std::mutex runMutex;
	std::condition_variable runCV;
	runstate_t runstate = RS_STARTED;

	std::atomic<bool> quit{false};
	std::thread subscriberThread;

	std::mutex writerMutex;
	std::condition_variable writeCV;
	bool writeNotify = false; // wakes the subscriber (set by writes and by commands)
	size_t writeSeq = 0;      // number of successful writes, to tell if anything was written since a read
	jlog_ctx* writerContext;
	jlog_ctx* readerContext;

	std::atomic<bool> oneItem{false};
	size_t minItems = 1;
	size_t maxItems = 1;
	size_t maxInterval = 0;
	size_t retryInterval = 1;

	std::string id;
	std::string url;
	std::string preamble, postamble;
	format_t format = F_JSONARRAY;
	bool tls_verify = true;
	std::vector<std::string> headers;
	std::string username;
	std::string password;
	std::string aws_sigv4;
	size_t timeout = 0;
	size_t connect_timeout = 0;

	std::string error;
};

struct bulkQueueConcurrency
{
	size_t concurrency = 0;
	std::atomic<size_t> current{0};
};

static std::map<std::string, std::shared_ptr<bulkQueue>> bulkQueues;
static std::map<std::string, bulkQueueConcurrency> bulkQueuesConcurrency;

static std::atomic<bool> curlQuit{false};
static std::thread curlThread;
static CURLM *curlMultiHandle = NULL;

static std::mutex curlQueueLock;
static std::queue<CURL*> curlQueue;

struct curlResult {
	std::mutex mtx;
	bool cvv = false;
	std::condition_variable cv;
	long status;
	std::string result;
};

static void curl_multi()
{
	pthread_setname_np(pthread_self(), "p/http-bulk/req");
	do {
		CURLMcode mc;

		int still_running;
		mc = curl_multi_perform(curlMultiHandle, &still_running);

		struct CURLMsg *m;
		do {
			int msgq = 0;
			m = curl_multi_info_read(curlMultiHandle, &msgq);
			if (m && (m->msg == CURLMSG_DONE))
			{
				CURL *e = m->easy_handle;

				curlResult* h;
				curl_easy_getinfo(e, CURLINFO_PRIVATE, &h);

				if (m->data.result != CURLE_OK)
				{
					h->status = -1;
					h->result = curl_easy_strerror(m->data.result);
				}
				else
					curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &h->status);

				{
					// notify while holding the lock: once it's released the subscriber may delete h
					std::lock_guard<std::mutex> lk(h->mtx);
					h->cvv = true;
					h->cv.notify_one();
				}

				curl_multi_remove_handle(curlMultiHandle, e);
				curl_easy_cleanup(e);
			}
		} while (m);

		int numfds;
		mc = curl_multi_poll(curlMultiHandle, NULL, 0, 10000, &numfds);

		curlQueueLock.lock();
		while (!curlQueue.empty())
		{
			CURL* curl = curlQueue.front();
			curl_multi_add_handle(curlMultiHandle, curl);
			curlQueue.pop();
		}
		curlQueueLock.unlock();
	} while (!curlQuit);
}

static size_t write_callback(char *data, size_t size, size_t nmemb, std::string* writerData)
{
	if (writerData == NULL)
		return 0;
	writerData->append((const char*)data, size*nmemb);
	return size * nmemb;
}

HALON_EXPORT
int Halon_version()
{
	return HALONMTA_PLUGIN_VERSION;
}

static void http_bulk(HalonHSLContext* hhc, HalonHSLArguments* args, HalonHSLValue* ret)
{
	HalonHSLValue* id_ = HalonMTA_hsl_argument_get(args, 0);
	if (!id_ || HalonMTA_hsl_value_type(id_) != HALONMTA_HSL_TYPE_STRING)
		return;
	HalonHSLValue* payload_ = HalonMTA_hsl_argument_get(args, 1);
	if (!payload_ || HalonMTA_hsl_value_type(payload_) != HALONMTA_HSL_TYPE_STRING)
		return;

	char* id = nullptr;
	HalonMTA_hsl_value_get(id_, HALONMTA_HSL_TYPE_STRING, &id, nullptr);
	char* payload = nullptr;
	size_t payloadlen = 0;
	HalonMTA_hsl_value_get(payload_, HALONMTA_HSL_TYPE_STRING, &payload, &payloadlen);

	auto bqc = bulkQueuesConcurrency.find(id);
	if (bqc == bulkQueuesConcurrency.end())
		return;
	std::string idbq = id;
	if (bqc->second.concurrency > 1)
	{
		size_t n = bqc->second.current++ % bqc->second.concurrency;
		if (n != 0)
			idbq += "." + std::to_string(n + 1);
	}
	auto x = bulkQueues.find(idbq);
	if (x == bulkQueues.end())
		return;

	bool r = false;
	std::unique_lock<std::mutex> lck(x->second->writerMutex);
	if (jlog_ctx_write(x->second->writerContext, payload, payloadlen) != 0)
	{
		syslog(LOG_CRIT, "http_bulk: jlog_ctx_write failed: %d %s", jlog_ctx_err(x->second->writerContext), jlog_ctx_err_string(x->second->writerContext));
	}
	else
	{
		r = true;
		++x->second->writeSeq;
		x->second->writeNotify = true;
		x->second->writeCV.notify_one();
	}

	HalonMTA_hsl_value_set(ret, HALONMTA_HSL_TYPE_BOOLEAN, &r, 0);
	return;
}

static void subscriber(std::shared_ptr<bulkQueue> queue)
{
	size_t failures = 0;
	auto lastSend = std::chrono::steady_clock::now();

	struct curl_slist* hdrs = nullptr;
	switch (queue->format)
	{
		case F_NDJSON:
			hdrs = curl_slist_append(hdrs, "Content-Type: application/x-ndjson");
		break;
		case F_JSONARRAY:
			hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
		break;
		case F_CUSTOM:
			/* no header */
		break;
	}
	for (const auto & i : queue->headers)
		hdrs = curl_slist_append(hdrs, i.c_str());

	while (!queue->quit)
	{
		/* check if runstate running */
		{
			std::unique_lock<std::mutex> lk(queue->runMutex);
			queue->runCV.wait(lk, [queue]{ queue->runstate = queue->runstate != RS_STARTED ? RS_STOPPED : RS_STARTED; return queue->runstate == RS_STARTED || queue->quit; });
		}
		// woken up for shutdown: don't resume a stopped queue
		if (queue->quit)
			break;

		jlog_id begin, end;
		int count;
		size_t seq;
		{
			// read under the writer lock, so writeSeq != seq later means "written after this read"
			std::unique_lock<std::mutex> lk(queue->writerMutex);
			seq = queue->writeSeq;
			count = jlog_ctx_read_interval(queue->readerContext, &begin, &end);
		}
		if (queue->oneItem && count > 0)
			goto send;
		if (count < queue->minItems)
		{
			std::unique_lock<std::mutex> lk(queue->writerMutex);
			if (count > 0 && queue->maxInterval > 0)
			{
				queue->writeCV.wait_until(lk, lastSend + std::chrono::seconds(queue->maxInterval), [&queue] { return queue->writeNotify || queue->quit; });
				if (queue->quit)
					break;
				if (queue->writeNotify)
				{
					queue->writeNotify = false;
					// if something was written but we can't see it, the writer has moved on to the
					// next block file, so send what we have
					int count2 = jlog_ctx_read_interval(queue->readerContext, &begin, &end);
					if (count2 > 0 && count2 == count && queue->writeSeq != seq)
						goto send;
					continue;
				}
			}
			else
			{
				queue->writeCV.wait(lk, [&queue] { return queue->writeNotify || queue->quit; });
				queue->writeNotify = false;
				if (queue->quit)
					break;
				// if something was written but we can't see it, the writer has moved on to the
				// next block file, so send what we have
				int count2 = jlog_ctx_read_interval(queue->readerContext, &begin, &end);
				if (count2 > 0 && count2 == count && queue->writeSeq != seq)
					goto send;
				continue;
			}
		}

send:
		// don't start a new request once shutdown has begun; unsent items stay in the jlog
		if (queue->quit)
			break;
		lastSend = std::chrono::steady_clock::now();

		std::string payload = queue->preamble;

		if (queue->maxItems > 1 && queue->format == F_JSONARRAY)
			payload += "[";

		size_t items = 0;
		size_t limit = std::min(queue->oneItem ? (size_t)1 : queue->maxItems, (size_t)count);
		for (; items < limit; items++, JLOG_ID_ADVANCE(&begin))
		{
			end = begin;
			jlog_message m;
			if (jlog_ctx_read_message(queue->readerContext, &begin, &m) != 0)
			{
				syslog(LOG_CRIT, "http_bulk(%s): jlog_ctx_read_message failed: %d %s", queue->id.c_str(), jlog_ctx_err(queue->readerContext), jlog_ctx_err_string(queue->readerContext));
				return;
			}
			if (queue->maxItems > 1 && items != 0 && queue->format == F_JSONARRAY)
				payload += ",";
			payload += std::string((char*)m.mess, m.mess_len);
			if (queue->format == F_NDJSON)
				payload += "\n";
		}
		if (queue->maxItems > 1 && queue->format == F_JSONARRAY)
			payload += "]";
		payload += queue->postamble;

		auto h = new curlResult;

		CURL* curl = curl_easy_init();
		curl_easy_setopt(curl, CURLOPT_URL, queue->url.c_str());
		curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "POST");
		curl_easy_setopt(curl, CURLOPT_PRIVATE, (void*)h);
		curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1);

		if (!queue->username.empty())
			curl_easy_setopt(curl, CURLOPT_USERNAME, queue->username.c_str());
		if (!queue->password.empty())
			curl_easy_setopt(curl, CURLOPT_PASSWORD, queue->password.c_str());
		if (!queue->aws_sigv4.empty())
			curl_easy_setopt(curl, CURLOPT_AWS_SIGV4, queue->aws_sigv4.c_str());
		if (queue->timeout)
			curl_easy_setopt(curl, CURLOPT_TIMEOUT, queue->timeout);
		if (queue->connect_timeout)
			curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, queue->connect_timeout);

		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, payload.size());

		curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ::write_callback);
		curl_easy_setopt(curl, CURLOPT_WRITEDATA, &h->result);
		curl_easy_setopt(curl, CURLOPT_POST, 1);
		curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

		if (!queue->tls_verify)
		{
			curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0);
			curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0);
		}

		queue->runMutex.lock();
		queue->http_working = true;
		queue->http_last_request_ts = lastSend;
		queue->runMutex.unlock();

		curlQueueLock.lock();
		curlQueue.push(curl);
		curl_multi_wakeup(curlMultiHandle);
		curlQueueLock.unlock();

		/* unique_lock scope: due to delete */
		{
			std::unique_lock<std::mutex> lck(h->mtx);
			h->cv.wait(lck, [h] { return h->cvv == true; });

			if (h->status / 100 == 2)
			{
				queue->http_requests_sent += 1;
				queue->http_item_sent += items;

				queue->runMutex.lock();
				queue->error.clear();
				queue->http_working = false;
				queue->runMutex.unlock();

				jlog_ctx_read_checkpoint(queue->readerContext, &end);
				failures = 0;
			}
			else
			{
				queue->http_requests_failed += 1;

				queue->runMutex.lock();
				queue->http_working = false;
				queue->error = std::to_string(h->status) + " " + h->result;
				queue->runMutex.unlock();

				++failures;
				if (failures == 1)
					syslog(LOG_CRIT, "http_bulk(%s): failed to send request to %s: %zd %s", queue->id.c_str(), queue->url.c_str(), h->status, h->result.c_str());
				if (failures > 30)
					syslog(LOG_CRIT, "http_bulk(%s): still unable to send request to %s: %zd %s", queue->id.c_str(), queue->url.c_str(), h->status, h->result.c_str());

				std::unique_lock<std::mutex> lk(queue->runMutex);
				queue->runCV.wait_for(lk, std::chrono::seconds(queue->retryInterval), [&queue] { return queue->runstate != RS_STARTED || queue->quit; });
			}
		}

		delete h;
	}
	curl_slist_free_all(hdrs);
}

HALON_EXPORT
bool Halon_command_execute(HalonCommandExecuteContext* hcec, size_t argc, const char* argv[], size_t argvl[], char** out, size_t* outlen)
{
	if (argc > 1 && (strcmp(argv[0], "start") == 0 || strcmp(argv[0], "start-one") == 0))
	{
		auto h = bulkQueues.find(argv[1]);
		if (h == bulkQueues.end())
		{
			*out = strdup("No such queue");
			return false;
		}

		h->second->runMutex.lock();
		h->second->runstate = RS_STARTED;
		h->second->oneItem = strcmp(argv[0], "start-one") == 0;
		h->second->runMutex.unlock();
		h->second->runCV.notify_one();

		std::unique_lock<std::mutex> lck(h->second->writerMutex);
		h->second->writeNotify = true;
		h->second->writeCV.notify_one();

		*out = strdup("OK");
		return true;
	}
	if (argc > 1 && strcmp(argv[0], "stop") == 0)
	{
		auto h = bulkQueues.find(argv[1]);
		if (h == bulkQueues.end())
		{
			*out = strdup("No such queue");
			return false;
		}

		h->second->runMutex.lock();
		h->second->runstate = RS_STOPPING;
		h->second->runMutex.unlock();
		h->second->runCV.notify_one();

		std::unique_lock<std::mutex> lck(h->second->writerMutex);
		h->second->writeNotify = true;
		h->second->writeCV.notify_one();

		*out = strdup("OK");
		return true;
	}
	if (argc > 1 && strcmp(argv[0], "status") == 0)
	{
		auto h = bulkQueues.find(argv[1]);
		if (h == bulkQueues.end())
		{
			*out = strdup("No such queue");
			return false;
		}

		std::string status;

		h->second->runMutex.lock();
		switch (h->second->runstate)
		{
			case RS_STARTED:
				status += "state: running\n";
			break;
			case RS_STOPPING:
				status += "state: stopping\n";
			break;
			case RS_STOPPED:
				status += "state: stopped\n";
			break;
		}
		status += "status: " + std::string(h->second->http_working ?
			("sending (" + std::to_string(std::chrono::duration<double>(std::chrono::steady_clock::now() - h->second->http_last_request_ts).count()) + "s)" ) :
			"idle") + "\n";
		if (!h->second->error.empty())
			status += "error: " + h->second->error + "\n";
		h->second->runMutex.unlock();
		status += "requests-sent: " + std::to_string(h->second->http_requests_sent) + "\n";
		status += "requests-failed: " + std::to_string(h->second->http_requests_failed) + "\n";
		status += "item-sent: " + std::to_string(h->second->http_item_sent);
		*out = strdup(status.c_str());
		return true;
	}
	if (argc > 1 && strcmp(argv[0], "last-error") == 0)
	{
		auto h = bulkQueues.find(argv[1]);
		if (h == bulkQueues.end())
		{
			*out = strdup("No such queue");
			return false;
		}

		h->second->runMutex.lock();
		if (h->second->error.empty())
		{
			h->second->runMutex.unlock();
			*out = strdup("No last error");
			return false;
		}

		*out = strdup(h->second->error.c_str());
		*outlen = strlen(*out);
		h->second->runMutex.unlock();

		return true;
	}
	if (argc > 1 && strcmp(argv[0], "count") == 0)
	{
		auto h = bulkQueues.find(argv[1]);
		if (h == bulkQueues.end())
		{
			*out = strdup("No such queue");
			return false;
		}

		std::unique_lock<std::mutex> lck(h->second->runMutex);
		if (h->second->runstate != RS_STOPPED)
		{
			*out = strdup("Queue must be stopped");
			return false;
		}

		jlog_id begin, end;
		int count = jlog_ctx_read_interval(h->second->readerContext, &begin, &end);
		*out = strdup(std::to_string(count).c_str());
		return true;
	}
	if (argc > 1 && strcmp(argv[0], "head") == 0)
	{
		auto h = bulkQueues.find(argv[1]);
		if (h == bulkQueues.end())
		{
			*out = strdup("No such queue");
			return false;
		}

		std::unique_lock<std::mutex> lck(h->second->runMutex);
		if (h->second->runstate != RS_STOPPED)
		{
			*out = strdup("Queue must be stopped");
			return false;
		}

		jlog_id begin, end;
		int count = jlog_ctx_read_interval(h->second->readerContext, &begin, &end);
		if (count < 1)
		{
			*out = strdup("Queue is empty");
			return false;
		}
		jlog_message m;
		if (jlog_ctx_read_message(h->second->readerContext, &begin, &m) != 0)
		{
			*out = strdup(jlog_ctx_err_string(h->second->readerContext));
			return false;
		}
		if (m.mess_len > 0)
		{
			*out = (char*)malloc(m.mess_len);
			memcpy(*out, m.mess, m.mess_len);
			*outlen = m.mess_len;
		}
		return true;
	}
	if (argc > 1 && strcmp(argv[0], "pop") == 0)
	{
		auto h = bulkQueues.find(argv[1]);
		if (h == bulkQueues.end())
		{
			*out = strdup("No such queue");
			return false;
		}

		std::unique_lock<std::mutex> lck(h->second->runMutex);
		if (h->second->runstate != RS_STOPPED)
		{
			*out = strdup("Queue must be stopped");
			return false;
		}

		jlog_id begin, end;
		int count = jlog_ctx_read_interval(h->second->readerContext, &begin, &end);
		if (count < 1)
		{
			*out = strdup("Queue is empty");
			return false;
		}
		if (jlog_ctx_read_checkpoint(h->second->readerContext, &begin) != 0)
		{
			*out = strdup(jlog_ctx_err_string(h->second->readerContext));
			return false;
		}

		*out = strdup("OK");
		return true;
	}
	if (argc > 1 && strcmp(argv[0], "clear") == 0)
	{
		auto h = bulkQueues.find(argv[1]);
		if (h == bulkQueues.end())
		{
			*out = strdup("No such queue");
			return false;
		}

		std::unique_lock<std::mutex> lck(h->second->runMutex);
		if (h->second->runstate != RS_STOPPED)
		{
			*out = strdup("Queue must be stopped");
			return false;
		}

		jlog_id begin, end;
		int count = jlog_ctx_read_interval(h->second->readerContext, &begin, &end);
		if (count > 0 && jlog_ctx_read_checkpoint(h->second->readerContext, &end) != 0)
		{
			*out = strdup(jlog_ctx_err_string(h->second->readerContext));
			return false;
		}
		*out = strdup("OK");
		return true;
	}

	*out = strdup("start|start-one|stop|status|count|head|pop|clear|last-error <queue>");
	return false;
}

HALON_EXPORT
bool Halon_init(HalonInitContext* hic)
{
	HalonConfig* cfg = nullptr;
	HalonMTA_init_getinfo(hic, HALONMTA_INIT_CONFIG, nullptr, 0, &cfg, nullptr);
	if (!cfg)
		return false;

	try {
		auto queues = HalonMTA_config_object_get(cfg, "queues");
		if (queues)
		{
			std::map<std::string, std::string> queueIds;                    // queue id -> configured queue it belongs to
			std::map<std::pair<dev_t, ino_t>, std::string> queuePaths;      // jlog directory -> queue id
			size_t l = 0;
			HalonConfig* queue;
			while ((queue = HalonMTA_config_array_get(queues, l++)))
			{
				const char* id_ = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "id"), nullptr);
				const char* path_ = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "path"), nullptr);
				const char* url = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "url"), nullptr);

				if (!id_ || !path_ || !url)
					throw std::runtime_error("missing required property");

				const char* format = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "format"), nullptr);
				const char* maxitems = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "max_items"), nullptr);
				const char* minitems = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "min_items"), nullptr);
				const char* maxinterval = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "max_interval"), nullptr);
				const char* retryinterval = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "retry_interval"), nullptr);
				const char* tls_verify = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "tls_verify"), nullptr);
				const char* preamble = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "preamble"), nullptr);
				const char* postamble = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "postamble"), nullptr);
				const char* username = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "username"), nullptr);
				const char* password = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "password"), nullptr);
				const char* aws_sigv4 = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "aws_sigv4"), nullptr);
				const char* timeout = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "timeout"), nullptr);
				const char* connect_timeout = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "connect_timeout"), nullptr);

				HalonConfig* headers = HalonMTA_config_object_get(queue, "headers");

				size_t concurrency = 1;
				const char* concurrency_ = HalonMTA_config_string_get(HalonMTA_config_object_get(queue, "concurrency"), nullptr);
				if (concurrency_)
					concurrency = strtoul(concurrency_, nullptr, 10);
				if (concurrency < 1)
					throw std::runtime_error(std::string(id_) + ": concurrency must be at least 1");

				auto& bqc = bulkQueuesConcurrency[id_];
				bqc.concurrency = concurrency;
				bqc.current = 0;

				for (size_t i = 0; i < concurrency; ++i)
				{
					std::string id = id_;
					std::string path = path_;

					if (i > 0)
					{
						id = id_ + std::string(".") + std::to_string(i + 1);
						path = path_ + std::string(".") + std::to_string(i + 1);
					}

					// queue ids, including the subqueue ids created by concurrency, must be unique
					auto usedId = queueIds.emplace(id, id_);
					if (!usedId.second)
						throw std::runtime_error(id + ": duplicate queue id" +
							(usedId.first->second != id_ ? " (queue " + usedId.first->second + " and queue " + id_ + ")" : ""));

					auto x = std::make_shared<bulkQueue>();
					x->id = id;

					if (headers)
					{
						size_t h = 0;
						HalonConfig* header;
						while ((header = HalonMTA_config_array_get(headers, h++)))
							x->headers.push_back(HalonMTA_config_string_get(header, nullptr));
					}

					jlog_ctx* ctx = jlog_new(path.c_str());
					if (jlog_ctx_init(ctx) != 0)
					{
						if (jlog_ctx_err(ctx) != JLOG_ERR_CREATE_EXISTS)
							throw std::runtime_error(path + std::string(": ") + jlog_ctx_err_string(ctx));
						jlog_ctx_add_subscriber(ctx, "subscriber1", JLOG_BEGIN);
					}
					jlog_ctx_close(ctx);

					// two queues must not share a jlog; compare the directory itself, so that
					// different spellings of the same path (//, relative, symlinks) are caught too
					struct stat st;
					if (stat(path.c_str(), &st) != 0)
						throw std::runtime_error(path + ": " + strerror(errno));
					auto usedPath = queuePaths.emplace(std::make_pair(st.st_dev, st.st_ino), id);
					if (!usedPath.second)
						throw std::runtime_error(id + ": path " + path + " is already used by queue " + usedPath.first->second);

					ctx = jlog_new(path.c_str());
					if (jlog_ctx_open_writer(ctx) != 0)
						throw std::runtime_error(path + std::string(": ") + jlog_ctx_err_string(ctx));
					x->writerContext = ctx;

					ctx = jlog_new(path.c_str());
					jlog_ctx_add_subscriber(ctx, "subscriber1", JLOG_BEGIN);
					if (jlog_ctx_open_reader(ctx, "subscriber1") != 0)
						throw std::runtime_error(path + std::string(": ") + jlog_ctx_err_string(ctx));
					x->readerContext = ctx;

					x->url = url;
					x->format = !format || strcmp(format, "ndjson") == 0 ? F_NDJSON :
								strcmp(format, "jsonarray") == 0 ? F_JSONARRAY : F_CUSTOM;
					x->tls_verify = !tls_verify || strcmp(tls_verify, "true") == 0 ? true : false;
					x->maxItems = !maxitems ? 1 : strtoul(maxitems, nullptr, 10);
					x->minItems = !minitems ? 1 : strtoul(minitems, nullptr, 10);
					x->maxInterval = !maxinterval ? 0 : strtoul(maxinterval, nullptr, 10);
					x->retryInterval = !retryinterval ? 1 : strtoul(retryinterval, nullptr, 10);
					x->preamble = preamble ? preamble : "";
					x->postamble = postamble ? postamble : "";
					x->username = username ? username : "";
					x->password = password ? password : "";
					x->aws_sigv4 = aws_sigv4 ? aws_sigv4 : "";
					x->connect_timeout = !connect_timeout ? 0 : strtoul(connect_timeout, nullptr, 10);
					x->timeout = !timeout ? 0 : strtoul(timeout, nullptr, 10);
					x->subscriberThread = std::thread([x] {
						pthread_setname_np(pthread_self(), "p/http-bulk/sub");
						subscriber(x);
					});

					bulkQueues[id] = x;
				}
			}
		}
	} catch (const std::runtime_error& e) {
		syslog(LOG_CRIT, "http_bulk: %s", e.what());
		return false;
	}

	curlMultiHandle = curl_multi_init();
	curlThread = std::thread(curl_multi);

	return true;
}

HALON_EXPORT
void Halon_cleanup()
{
	for (auto & i : bulkQueues)
	{
		{
			// set quit under both condition variables' mutexes, so the subscriber
			// can't check its wait predicate and then miss the notification below
			std::scoped_lock lk(i.second->runMutex, i.second->writerMutex);
			i.second->quit = true;
		}
		i.second->writeCV.notify_all();
		i.second->runCV.notify_one();
		i.second->subscriberThread.join();
		jlog_ctx_close(i.second->writerContext);
		jlog_ctx_close(i.second->readerContext);
	}
	curlQuit = true;
	curl_multi_wakeup(curlMultiHandle);
	curlThread.join();
}

HALON_EXPORT
bool Halon_hsl_register(HalonHSLRegisterContext* ptr)
{
	HalonMTA_hsl_register_function(ptr, "http_bulk", &http_bulk);
	HalonMTA_hsl_module_register_function(ptr, "http_bulk", &http_bulk);
	return true;
}
