#pragma once
#include "bdb.h"
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>

namespace bf2py {
    class debugger_session;

    class debugger : public bdb {
        // Published by the DAP reader. Output callbacks also take a snapshot.
        std::mutex _mutex;
        std::condition_variable _connected;
        std::shared_ptr<debugger_session> _session;
        bool _wait_for_connection = true;

        // Only the traced thread accesses this state. An evaluation can
        // temporarily release the GIL and allow another thread to enter.
        std::atomic_flag _tracing = ATOMIC_FLAG_INIT;
        std::shared_ptr<debugger_session> _active;

    public:
        void attach(std::shared_ptr<debugger_session> session);
        void detach();
        void wait_for_connection(bool wait) { _wait_for_connection = wait; }
        void setHostModule(const std::map<std::string, PyCFunction>& hostModule);
        void log(const std::u8string& msg);
        void log(const std::string& msg);
        int trace_dispatch(PyFrameObject* frame, int event, PyObject* arg) override;

    private:
        std::shared_ptr<debugger_session> session();
        void user_entry(PyFrameObject* frame);
        void user_call(PyFrameObject* frame) override;
        void user_line(PyFrameObject* frame) override;
        void user_return(PyFrameObject* frame, PyObject* returnValue) override;
        void user_exception(PyFrameObject* frame, PyObject* arg) override;
        void on_breakpoint_error(Breakpoint& bp, const std::string& message) override;
        void do_clear(Breakpoint&) override {}
    };
}
