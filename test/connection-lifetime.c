// Plain-guest test: when is an XPC connection freed, relative to the handlers that can still run on it?
//
// Documented (xpc_connection_cancel, xpc_connection_set_event_handler, xpc_connection_send_message_with_reply):
//   * after xpc_connection_cancel, messages awaiting replies have their reply handlers invoked with
//     XPC_ERROR_CONNECTION_INVALID; the event handler is called one last time with the same error and never again.
//   * cancellation is non-preemptive: a running handler finishes first.
// Not in the public documentation (GUESS, NEEDS-REAL-MAC, see the PR body):
//   * releasing the last reference of an active, not cancelled connection: libxpc cancels it and keeps the object alive
//     until every handler that can still run on it has returned. The test only requires that nothing crashes, every
//     reply handler is called exactly once with a reply or XPC_ERROR_CONNECTION_INVALID, no handler runs on a freed
//     connection, and every connection is freed.
//
// The test is its own service: launchd runs "connection-lifetime --serve" under the name below (plist installed with the
// tests); the cases are the client. Every case runs in a forked child, so a crash is reported as a FAIL line of the
// case that caused it. Detecting a handler that runs on a freed connection does not rely on crashing: the connection's
// finalizer marks it freed, and every handler checks the mark.
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <xpc/xpc.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#define LIFETIME_SERVICE_NAME "org.darlinghq.libxpc.test-lifetime-service"

// what the service does with a message ("op")
#define OP_KEY "op"
#define OP_HELLO "hello"   // answers with a reply
#define OP_SILENT "silent" // never answers
#define OP_PUSH "push"     // sends "count" messages to the client, unasked
#define COUNT_KEY "count"

extern void* objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void* pool);

#define WAIT_SECONDS 15

//
// the service
//

static void serve_peer(xpc_connection_t peer) {
	xpc_connection_set_event_handler(peer, ^(xpc_object_t m) {
		if (xpc_get_type(m) != XPC_TYPE_DICTIONARY) {
			return;
		}
		const char* op = xpc_dictionary_get_string(m, OP_KEY);
		if (op == NULL) {
			return;
		}
		xpc_connection_t from = xpc_dictionary_get_remote_connection(m);
		if (strcmp(op, OP_HELLO) == 0) {
			xpc_object_t reply = xpc_dictionary_create_reply(m);
			if (reply) {
				xpc_dictionary_set_string(reply, "k", "reply");
				xpc_connection_send_message(from, reply);
				xpc_release(reply);
			}
		} else if (strcmp(op, OP_PUSH) == 0) {
			int64_t count = xpc_dictionary_get_int64(m, COUNT_KEY);
			for (int64_t i = 0; i < count; i++) {
				xpc_object_t push = xpc_dictionary_create(NULL, NULL, 0);
				xpc_dictionary_set_int64(push, "i", i);
				xpc_connection_send_message(from, push);
				xpc_release(push);
			}
		}
	});
	xpc_connection_resume(peer);
}

static int serve(void) {
	xpc_connection_t listener = xpc_connection_create_mach_service(LIFETIME_SERVICE_NAME, NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) == XPC_TYPE_CONNECTION) {
			serve_peer((xpc_connection_t)peer);
		}
	});
	xpc_connection_resume(listener);
	dispatch_main();
	return 0;
}

//
// bookkeeping of the cases (per process: each case is a fresh child)
//

static atomic_int failures;

#define FAIL(...) do { fprintf(stderr, "  detail: " __VA_ARGS__); fputc('\n', stderr); atomic_fetch_add(&failures, 1); } while (0)

static atomic_int g_finalized;        // connections freed
static atomic_int g_early_finalized;  // freed while one of their handlers was running
static atomic_int g_late_handler;     // handlers that started after their connection was freed
static atomic_int g_reply_calls;      // reply handler invocations
static atomic_int g_reply_invalid;
static atomic_int g_reply_other;      // anything else, including the interrupted error
static atomic_int g_invalid_events;   // final events delivered to event handlers
static atomic_int g_events_after_invalid;
static atomic_int g_messages;         // messages delivered to event handlers

// One per connection. Never freed: a handler that runs late must not turn into a crash of the test itself.
typedef struct {
	atomic_int active;    // handlers currently running
	atomic_int invalid;   // 1 once the final event started
	atomic_int finalized; // 1 once the connection was freed
} rec_t;

static void rec_finalizer(void* value) {
	rec_t* rec = value;
	atomic_store(&rec->finalized, 1);
	atomic_fetch_add(&g_finalized, 1);
	if (atomic_load(&rec->active)) {
		atomic_fetch_add(&g_early_finalized, 1);
	}
}

static int wait_until(int (^done)(void)) {
	for (int i = 0; i < WAIT_SECONDS * 200; i++) {
		if (done()) {
			return 1;
		}
		usleep(5000);
	}
	return done();
}

static void handler_enter(rec_t* rec) {
	if (atomic_load(&rec->finalized)) {
		atomic_fetch_add(&g_late_handler, 1);
	}
	atomic_fetch_add(&rec->active, 1);
}

static void handler_leave(rec_t* rec) {
	atomic_fetch_sub(&rec->active, 1);
}

static void event_body(rec_t* rec, xpc_object_t event) {
	handler_enter(rec);
	if (event == XPC_ERROR_CONNECTION_INVALID) {
		if (atomic_exchange(&rec->invalid, 1)) {
			atomic_fetch_add(&g_events_after_invalid, 1);
		}
		atomic_fetch_add(&g_invalid_events, 1);
	} else if (atomic_load(&rec->invalid)) {
		atomic_fetch_add(&g_events_after_invalid, 1);
	} else if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) {
		atomic_fetch_add(&g_messages, 1);
	}
	handler_leave(rec);
}

// reply handler body: records what arrived; touches the connection the way a handler can (the reply's remote
// connection), and stays in the handler for hold_us
static void reply_body(rec_t* rec, xpc_object_t r, int hold_us) {
	void* pool = objc_autoreleasePoolPush();
	handler_enter(rec);
	atomic_fetch_add(&g_reply_calls, 1);
	if (r == XPC_ERROR_CONNECTION_INVALID) {
		atomic_fetch_add(&g_reply_invalid, 1);
	} else if (xpc_get_type(r) == XPC_TYPE_DICTIONARY) {
		(void)xpc_dictionary_get_remote_connection(r);
	} else {
		atomic_fetch_add(&g_reply_other, 1);
	}
	if (hold_us) {
		usleep(hold_us);
	}
	handler_leave(rec);
	objc_autoreleasePoolPop(pool);
}

static dispatch_queue_t client_queue(void) {
	return dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
}

static xpc_connection_t new_client(rec_t* rec) {
	xpc_connection_t c = xpc_connection_create_mach_service(LIFETIME_SERVICE_NAME, client_queue(), 0);
	xpc_connection_set_context(c, rec);
	xpc_connection_set_finalizer_f(c, rec_finalizer);
	xpc_connection_set_event_handler(c, ^(xpc_object_t event) {
		event_body(rec, event);
	});
	xpc_connection_resume(c);
	return c;
}

static rec_t* new_rec(void) {
	return calloc(1, sizeof(rec_t));
}

static xpc_object_t request(const char* op, int64_t count) {
	xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
	xpc_dictionary_set_string(m, OP_KEY, op);
	xpc_dictionary_set_int64(m, COUNT_KEY, count);
	return m;
}

static void send_with_reply(xpc_connection_t c, rec_t* rec, const char* op, dispatch_queue_t replyq, int hold_us) {
	xpc_object_t m = request(op, 0);
	xpc_connection_send_message_with_reply(c, m, replyq, ^(xpc_object_t r) {
		reply_body(rec, r, hold_us);
	});
	xpc_release(m);
}

// What every case ends with: n connections freed, the expected reply handler calls made (once each, with a reply or the
// invalid error), nothing running on a freed connection, nothing after the final event.
static void expect_done(const char* what, int n, int replies) {
	if (!wait_until(^int { return atomic_load(&g_finalized) >= n && atomic_load(&g_reply_calls) >= replies; })) {
		FAIL("%s: after %d s %d of %d connections were freed and %d of %d reply handlers had run", what, WAIT_SECONDS,
		     atomic_load(&g_finalized), n, atomic_load(&g_reply_calls), replies);
	}
	usleep(200000); // anything running late shows up in the counters below
	if (atomic_load(&g_reply_calls) > replies) {
		FAIL("%s: %d reply handler calls for %d messages", what, atomic_load(&g_reply_calls), replies);
	}
	if (atomic_load(&g_reply_other)) {
		FAIL("%s: %d replies were not a dictionary and not the invalid error (the interrupted error, for example, is for a "
		     "peer that went away, not for a cancelled connection)", what, atomic_load(&g_reply_other));
	}
	if (atomic_load(&g_late_handler)) {
		FAIL("%s: %d handlers started on a connection that was already freed", what, atomic_load(&g_late_handler));
	}
	if (atomic_load(&g_early_finalized)) {
		FAIL("%s: %d connections were freed while one of their handlers was running", what, atomic_load(&g_early_finalized));
	}
	if (atomic_load(&g_events_after_invalid)) {
		FAIL("%s: %d events were delivered after the invalid error", what, atomic_load(&g_events_after_invalid));
	}
}

//
// the cases; each returns the number of failures
//

// The service does not answer in the first four cases, so no reply races with the cancellation: a reply that arrives at
// the moment the connection is cancelled can crash libdispatch's mach channel itself (its reply bookkeeping), which is
// not a libxpc lifetime problem and is not covered here (see the PR description).

// send with a reply handler, then release the last reference without cancelling
static int case_release_reply(int n) {
	for (int i = 0; i < n; i++) {
		rec_t* rec = new_rec();
		xpc_connection_t c = new_client(rec);
		send_with_reply(c, rec, OP_SILENT, client_queue(), 0);
		xpc_release(c);
	}
	expect_done("release without cancel, with reply", n, n);
	return atomic_load(&failures);
}

// cancel and release right after sending, with a reply handler
static int case_cancel_release_reply(int n) {
	for (int i = 0; i < n; i++) {
		rec_t* rec = new_rec();
		xpc_connection_t c = new_client(rec);
		send_with_reply(c, rec, OP_SILENT, client_queue(), 0);
		xpc_connection_cancel(c);
		xpc_release(c);
	}
	expect_done("cancel and release, with reply", n, n);
	return atomic_load(&failures);
}

// the same without a reply handler: the final event is delivered exactly once to every connection
static int case_cancel_release_noreply(int n) {
	for (int i = 0; i < n; i++) {
		rec_t* rec = new_rec();
		xpc_connection_t c = new_client(rec);
		xpc_object_t m = request(OP_SILENT, 0);
		xpc_connection_send_message(c, m);
		xpc_release(m);
		xpc_connection_cancel(c);
		xpc_release(c);
	}
	expect_done("cancel and release, no reply", n, 0);
	if (atomic_load(&g_invalid_events) != n) {
		FAIL("cancel and release, no reply: %d final events for %d connections", atomic_load(&g_invalid_events), n);
	}
	return atomic_load(&failures);
}

// release without cancel, no reply handler
static int case_release_noreply(int n) {
	for (int i = 0; i < n; i++) {
		rec_t* rec = new_rec();
		xpc_connection_t c = new_client(rec);
		xpc_object_t m = request(OP_SILENT, 0);
		xpc_connection_send_message(c, m);
		xpc_release(m);
		xpc_release(c);
	}
	expect_done("release without cancel, no reply", n, 0);
	return atomic_load(&failures);
}

// the service never answers: cancelling gives the pending reply handler the invalid error (documented), while the
// caller still holds its reference, and the connection is still there while the handler runs
static int case_cancel_error(void) {
	rec_t* rec = new_rec();
	xpc_connection_t c = new_client(rec);
	send_with_reply(c, rec, OP_SILENT, client_queue(), 50000);
	usleep(100000); // let the message reach the service
	xpc_connection_cancel(c);
	if (!wait_until(^int { return atomic_load(&g_reply_calls) >= 1 && atomic_load(&g_invalid_events) >= 1; })) {
		FAIL("cancel with a pending reply: %d reply handler calls, %d final events after %d s", atomic_load(&g_reply_calls),
		     atomic_load(&g_invalid_events), WAIT_SECONDS);
	}
	if (atomic_load(&g_reply_invalid) != 1) {
		FAIL("cancel with a pending reply: the reply handler got the invalid error %d times, %d other replies",
		     atomic_load(&g_reply_invalid), atomic_load(&g_reply_other));
	}
	xpc_release(c);
	expect_done("cancel with a pending reply", 1, 1);
	return atomic_load(&failures);
}

// the same, but the last reference is released instead of cancelling (not documented, see the header comment)
static int case_release_error(void) {
	rec_t* rec = new_rec();
	xpc_connection_t c = new_client(rec);
	send_with_reply(c, rec, OP_SILENT, client_queue(), 50000);
	usleep(100000);
	xpc_release(c);
	expect_done("release with a pending reply", 1, 1);
	if (atomic_load(&g_reply_invalid) != 1) {
		FAIL("release with a pending reply: the reply handler got the invalid error %d times, %d other replies",
		     atomic_load(&g_reply_invalid), atomic_load(&g_reply_other));
	}
	return atomic_load(&failures);
}

// the reply arrived, the reply queue is busy, the last reference is released: the handler then runs (and uses the
// connection); the connection stays alive until it returns
static int case_queued_reply(int cancel, int n) {
	for (int i = 0; i < n; i++) {
		dispatch_queue_t rq = dispatch_queue_create("connection-lifetime.reply", NULL);
		dispatch_semaphore_t gate = dispatch_semaphore_create(0);
		dispatch_async(rq, ^{ dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER); });
		rec_t* rec = new_rec();
		xpc_connection_t c = new_client(rec);
		send_with_reply(c, rec, OP_HELLO, rq, 20000);
		usleep(150000); // the reply arrives and waits behind the gate
		if (cancel) {
			xpc_connection_cancel(c);
		}
		xpc_release(c);
		usleep(50000);
		dispatch_semaphore_signal(gate);
	}
	expect_done(cancel ? "queued reply, cancel and release" : "queued reply, release", n, n);
	return atomic_load(&failures);
}

// a message is being handled by the event handler when the last reference is released (with or without cancel): what
// the handler captured stays valid and the connection is freed only after the handler returned
static int case_running_handler(int cancel) {
	rec_t* rec = new_rec();
	dispatch_semaphore_t inside = dispatch_semaphore_create(0), go = dispatch_semaphore_create(0);
	__block atomic_int first = 1;
	xpc_connection_t c = xpc_connection_create_mach_service(LIFETIME_SERVICE_NAME, client_queue(), 0);
	xpc_connection_set_context(c, rec);
	xpc_connection_set_finalizer_f(c, rec_finalizer);
	xpc_connection_set_event_handler(c, ^(xpc_object_t event) {
		if (event != XPC_ERROR_CONNECTION_INVALID && atomic_exchange(&first, 0)) {
			handler_enter(rec);
			dispatch_semaphore_signal(inside);
			dispatch_semaphore_wait(go, DISPATCH_TIME_FOREVER);
			usleep(50000);
			atomic_fetch_add(&g_messages, 1);
			handler_leave(rec);
			return;
		}
		event_body(rec, event);
	});
	xpc_connection_resume(c);
	xpc_object_t m = request(OP_PUSH, 1);
	xpc_connection_send_message(c, m);
	xpc_release(m);
	if (dispatch_semaphore_wait(inside, dispatch_time(DISPATCH_TIME_NOW, WAIT_SECONDS * NSEC_PER_SEC))) {
		FAIL("running handler: the service's message did not arrive");
		return atomic_load(&failures);
	}
	if (cancel) {
		xpc_connection_cancel(c);
	}
	xpc_release(c);
	usleep(100000);
	dispatch_semaphore_signal(go);
	expect_done(cancel ? "running handler, cancel and release" : "running handler, release", 1, 0);
	return atomic_load(&failures);
}

// control for the cases above: messages the service pushes arrive at the event handler
static int case_push_delivery(void) {
	rec_t* rec = new_rec();
	xpc_connection_t c = new_client(rec);
	xpc_object_t m = request(OP_PUSH, 5);
	xpc_connection_send_message(c, m);
	xpc_release(m);
	if (!wait_until(^int { return atomic_load(&g_messages) >= 5; })) {
		FAIL("push: %d of 5 pushed messages arrived after %d s", atomic_load(&g_messages), WAIT_SECONDS);
	}
	xpc_connection_cancel(c);
	xpc_release(c);
	expect_done("push", 1, 0);
	return atomic_load(&failures);
}

// messages keep arriving while the last reference is released
static int case_message_flood(int n, int pushes) {
	for (int i = 0; i < n; i++) {
		rec_t* rec = new_rec();
		xpc_connection_t c = new_client(rec);
		xpc_object_t m = request(OP_PUSH, pushes);
		xpc_connection_send_message(c, m);
		xpc_release(m);
		usleep((i % 4) * 1500);
		xpc_release(c);
	}
	expect_done("messages while released", n, 0);
	return atomic_load(&failures);
}

// sending after cancelling: the reply handler is still called, with the invalid error
static int case_send_after_cancel(int n) {
	for (int i = 0; i < n; i++) {
		rec_t* rec = new_rec();
		xpc_connection_t c = new_client(rec);
		xpc_connection_cancel(c);
		send_with_reply(c, rec, OP_HELLO, client_queue(), 0);
		xpc_release(c);
	}
	expect_done("send after cancel", n, n);
	if (atomic_load(&g_reply_invalid) != n) {
		FAIL("send after cancel: %d of %d reply handlers got the invalid error", atomic_load(&g_reply_invalid), n);
	}
	return atomic_load(&failures);
}

//
// harness
//

// A case that cannot reach the service says so instead of reporting its own result; the connection is kept for the life
// of the child (the only thing in this program that is never released).
static int service_ready(void) {
	xpc_connection_t ping = xpc_connection_create_mach_service(LIFETIME_SERVICE_NAME, client_queue(), 0);
	xpc_connection_set_event_handler(ping, ^(xpc_object_t event) { (void)event; });
	xpc_connection_resume(ping);
	for (int i = 0; i < WAIT_SECONDS; i++) {
		__block int ok = 0;
		dispatch_semaphore_t answered = dispatch_semaphore_create(0);
		xpc_object_t m = request(OP_HELLO, 0);
		xpc_connection_send_message_with_reply(ping, m, client_queue(), ^(xpc_object_t reply) {
			ok = xpc_get_type(reply) == XPC_TYPE_DICTIONARY;
			dispatch_semaphore_signal(answered);
		});
		xpc_release(m);
		if (!dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) && ok) {
			return 1;
		}
	}
	FAIL("the test service did not answer");
	return 0;
}

static int timeouts; // consecutive cases that ran into the alarm

static int run_case(const char* name, int (^body)(void)) {
	fflush(stdout);
	fflush(stderr);
	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		return 1;
	}
	if (pid == 0) {
		alarm(WAIT_SECONDS * 2);
		_exit(!service_ready() || body() ? 1 : 0);
	}
	int status = 0;
	waitpid(pid, &status, 0);
	if (WIFSIGNALED(status)) {
		printf("FAIL: %s: the process died with signal %d\n", name, WTERMSIG(status));
		timeouts = WTERMSIG(status) == SIGALRM ? timeouts + 1 : 0;
		if (timeouts >= 2) {
			printf("FAIL: two cases in a row timed out, the service is not answering; the remaining cases are not run\n");
			exit(1);
		}
		return 1;
	}
	timeouts = 0;
	if (WEXITSTATUS(status) != 0) {
		printf("FAIL: %s\n", name);
		return 1;
	}
	printf("PASS: %s\n", name);
	return 0;
}

// The first argument selects cases: a part of a name, or "=" and a whole name.
static int selected(const char* only, const char* name) {
	if (only == NULL) {
		return 1;
	}
	return only[0] == '=' ? strcmp(only + 1, name) == 0 : strstr(name, only) != NULL;
}

#define CASE(name, expr) do { if (selected(only, name)) { bad += run_case(name, ^int { return (expr); }); } } while (0)

int main(int argc, char** argv) {
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1 && strcmp(argv[1], "--serve") == 0) {
		return serve();
	}
	const char* only = argc > 1 && argv[1][0] ? argv[1] : NULL;
	int repeat = argc > 2 ? atoi(argv[2]) : 1; // runs the selected cases again, to look for rare failures
	int bad = 0;

	for (int round = 0; round < repeat; round++) {

	CASE("push-delivery", case_push_delivery());
	CASE("release-reply-20", case_release_reply(20));
	CASE("release-reply-60", case_release_reply(60));
	CASE("release-noreply-200", case_release_noreply(200));
	CASE("cancel-release-reply-20", case_cancel_release_reply(20));
	CASE("cancel-release-reply-60", case_cancel_release_reply(60));
	// no 200-connection variant with a reply pending: 200 concurrent connections to a launchd-registered service
	// wedge the guest's launchd (the parent of this branch too), which makes such a case unusable as a test
	CASE("cancel-release-noreply-200", case_cancel_release_noreply(200));
	CASE("send-after-cancel-20", case_send_after_cancel(20));
	CASE("cancel-error", case_cancel_error());
	CASE("release-error", case_release_error());
	CASE("queued-reply-release", case_queued_reply(0, 10));
	CASE("queued-reply-cancel-release", case_queued_reply(1, 10));
	CASE("running-handler-release", case_running_handler(0));
	CASE("running-handler-cancel-release", case_running_handler(1));
	CASE("message-flood", case_message_flood(50, 20));
	}

	return bad ? 1 : 0;
}
