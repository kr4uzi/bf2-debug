#include "debugger.h"
#include "debugger_session.h"
#include <filesystem>
#include <format>
using namespace bf2py;

std::shared_ptr<debugger_session> debugger::session()
{
    std::lock_guard lock(_mutex);
    return _session;
}

void debugger::attach(std::shared_ptr<debugger_session> session)
{
    {
        std::lock_guard lock(_mutex);
        _session = std::move(session);
    }
    _connected.notify_all();
}

void debugger::detach()
{
    std::shared_ptr<debugger_session> old;
    {
        std::lock_guard lock(_mutex);
        old = std::move(_session);
        _wait_for_connection = false;
    }
    if (old)
        old->close();
    _connected.notify_all();
}

int debugger::trace_dispatch(PyFrameObject* frame, int event, PyObject* arg)
{
    if (_tracing.test_and_set())
        return 0;
    struct release {
        std::atomic_flag& flag;
        ~release() { flag.clear(); }
    } guard{_tracing};

    // The C trace callback owns the interpreter state. Never hand a frame
    // to the socket thread or wait for that thread to acquire the GIL.
    PyErrorScope errors;
    try {
        bool entry = false;
        {
            std::unique_lock lock(_mutex);
            if (event == PyTrace_CALL && !frame->f_back && _wait_for_connection) {
                _connected.wait(lock, [&] { return _session || !_wait_for_connection; });
                entry = _wait_for_connection;
                _wait_for_connection = false;
            }
            if (_active != _session) {
                reset();
                _breaks.clear();
                set_exception_mode(exception_mode::NEVER);
                _active = _session;
            }
        }
        if (!_active)
            return 0;

        _active->poll(frame->f_tstate->thread_id);
        if (entry)
            user_entry(frame);
        else
            return bdb::trace_dispatch(frame, event, arg);
    } catch (const std::exception& e) {
        // A debugger error must not unwind through the interpreter.
        reset();
        log(std::format("Debugger error: {}\n", e.what()));
    }
    return 0;
}

void debugger::setHostModule(const std::map<std::string, PyCFunction>& hostModule)
{
    auto client = session();
    auto it = hostModule.find("sgl_getModDirectory");
    if (client && it != hostModule.end()) {
        PyErrorScope errors;
        PyNewRef modDir = it->second(nullptr, nullptr);
        if (modDir && PyString_Check(modDir.get()))
            client->send_modpath(std::format("{};{}", std::filesystem::current_path().string(), PyString_AsString(modDir)));
    }
}

void debugger::user_entry(PyFrameObject* frame)
{
    _active->interact(frame, "entry");
}

void debugger::user_call(PyFrameObject* frame)
{
    if (stop_here(frame))
        _active->interact(frame, "step");
}

void debugger::user_line(PyFrameObject* frame)
{
    _active->interact(frame, _currentbp ? "breakpoint" : "step");
}

void debugger::user_return(PyFrameObject* frame, PyObject* value)
{
    PyFrame_FastToLocals(frame);
    if (frame->f_locals && value)
        PyDict_SetItemString(frame->f_locals, "__return__", value);
    _active->interact(frame, "step");
}

void debugger::user_exception(PyFrameObject* frame, PyObject* excInfo)
{
    auto type = PyTuple_GET_ITEM(excInfo, 0);
    auto value = PyTuple_GET_ITEM(excInfo, 1);
    PyFrame_FastToLocals(frame);
    if (frame->f_locals) {
        // Both tuple items are borrowed from the trace argument.
        PyNewRef pair = Py_BuildValue((char*)"(OO)", type, value);
        if (pair)
            PyDict_SetItemString(frame->f_locals, "__exception__", pair);
    }
    _active->interact(frame, "exception", py_utils::string(type) + ": " + py_utils::string(value, true));
}

void debugger::on_breakpoint_error(Breakpoint&, const std::string& message)
{
    log(std::format("breakpoint eval error: {}\n", message));
}

void debugger::log(const std::string& msg)
{
    if (auto client = session())
        client->send_output(msg);
}

void debugger::log(const std::u8string& msg)
{
    log(std::string(msg.begin(), msg.end()));
}
