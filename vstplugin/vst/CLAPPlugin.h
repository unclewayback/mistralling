#pragma once

#include "Interface.h"
#include "PluginFactory.h"
#include "Lockfree.h"

#if USE_CLAP

#include "clap/clap.h"

#include <atomic>
#include <unordered_map>
#include <vector>

namespace vst {

class CLAPFactory final : public PluginFactory {
 public:
    CLAPFactory(const std::string& path, bool probe);
    ~CLAPFactory();

    // probe a single plugin
    PluginDesc::const_ptr probePlugin(int id) const override;
    // create a new plugin instance
    IPlugin::ptr create(const std::string& name, bool editor) const override;
    // get the plugin descriptor by index (must call doLoad() first!)
    const clap_plugin_descriptor_t *getDescriptor(uint32_t index) const;
    // create a plugin instance by its id (must call doLoad() first!)
    const clap_plugin_t *createPlugin(const clap_host_t *host,
                                      const char *pluginId) const;
 private:
    void doLoad();
    const clap_plugin_entry_t *entry_ = nullptr;
    const clap_plugin_factory_t *clapFactory_ = nullptr;
    bool initialized_ = false;
    // subplugins
    PluginDesc::SubPluginList subPlugins_;
    std::unordered_map<std::string, int> subPluginMap_;
};

//----------------------------------------------------------------------

class CLAPPlugin final : public IPlugin {
 public:
    CLAPPlugin(CLAPFactory& factory, uint32_t index,
               IFactory::const_ptr f, PluginDesc::const_ptr desc, bool editor);
    ~CLAPPlugin();

    const PluginDesc& info() const override { return *info_; }
    PluginDesc::const_ptr getInfo() const { return info_; }

    void setupProcessing(double sampleRate, int maxBlockSize,
                         ProcessPrecision precision, ProcessMode mode) override;
    void process(ProcessData& data) override;
    void suspend() override;
    void resume() override;
    void setBypass(Bypass state) override;
    void setNumSpeakers(int *input, int numInputs, int *output, int numOutputs) override;
    int getLatencySamples() override;

    void setListener(IPluginListener* listener) override {
        listener_ = listener;
    }

    void setTempoBPM(double tempo) override;
    void setTimeSignature(int numerator, int denominator) override;
    void setTransportPlaying(bool play) override;
    void setTransportRecording(bool record) override;
    void setTransportAutomationWriting(bool writing) override;
    void setTransportAutomationReading(bool reading) override;
    void setTransportCycleActive(bool active) override;
    void setTransportCycleStart(double beat) override;
    void setTransportCycleEnd(double beat) override;
    void setTransportPosition(double beat) override;
    double getTransportPosition() const override;

    void sendMidiEvent(const MidiEvent& event) override;
    void sendSysexEvent(const SysexEvent& event) override;

    void setParameter(int index, float value, int sampleOffset = 0) override;
    bool setParameter(int index, std::string_view str, int sampleOffset = 0) override;
    float getParameter(int index) const override;
    size_t getParameterString(int index, ParamStringBuffer& buffer) const override;
    bool getParameterRange(int index, double& minValue,
                           double& maxValue) const override;

    // CLAP only: polyphonic modulation
    void setNoteModulation(int noteId, int channel, int key,
                           int paramIndex, float offset) override;
    void sendNoteExpression(int noteId, int channel, int key,
                            int expressionId, double value) override;

    void setProgram(int index) override;
    void setProgramName(std::string_view name) override;
    int getProgram() const override;
    std::string getProgramName() const override;
    std::string getProgramNameIndexed(int index) const override;

    void readProgramFile(const std::string& path) override;
    void readProgramData(const char *data, size_t size) override;
    void writeProgramFile(const std::string& path) override;
    void writeProgramData(std::string& buffer) override;
    void readBankFile(const std::string& path) override;
    void readBankData(const char *data, size_t size) override;
    void writeBankFile(const std::string& path) override;
    void writeBankData(std::string& buffer) override;

    void openEditor(void *window) override;
    void closeEditor() override;
    bool getEditorRect(Rect& rect) const override;
    void updateEditor() override;
    void checkEditorSize(int& width, int& height) const override;
    void resizeEditor(int width, int height) override;

    IWindow* getWindow() const override {
        return window_.get();
    }

    // called by the host GUI callbacks (clap_host_gui_t)
    void onGuiClosed(bool wasDestroyed);

    // called by the host timer callbacks (clap_host_timer_support_t)
    bool registerTimer(clap_id timerId, uint32_t periodMs);
    void unregisterTimer(clap_id timerId);
    void fireTimer(clap_id timerId);
    // called by the host fd callbacks (clap_host_posix_fd_support_t);
    // only CLAP_POSIX_FD_READ is supported (that's all our event loop polls)
    bool registerPosixFd(int fd, uint32_t flags);
    bool modifyPosixFd(int fd, uint32_t flags);
    void unregisterPosixFd(int fd);
    // called by the fd event handler when the fd becomes readable
    void fireFdEvent(int fd);
    // called by clap_host.request_callback / clap_host_params.request_flush;
    // they only set pending flags, the actual work happens in
    // pumpPluginEvents() on a non-audio thread
    void onRequestCallback(){ mainThreadCallbackPending_ = true; }
    void onParamsFlushRequest(){ paramsFlushPending_ = true; }

    // refresh the parameter value cache from the plugin
    // (called by clap_host_params.rescan)
    void updateParamCache();
    // schedule a few delayed cache refreshes on the UI event loop; JUCE based
    // plug-ins (e.g. Surge XT) apply loaded state to their parameter objects
    // asynchronously, so a synchronous refresh reads stale values
    void scheduleParamRefresh();
 private:
    // union of all CLAP core events we send to the plugin
    union ClapEventData {
        clap_event_header_t header;
        clap_event_note_t note;
        clap_event_note_expression_t noteExpression;
        clap_event_param_value_t paramValue;
        clap_event_param_mod_t paramMod;
        clap_event_midi_t midi;
        clap_event_midi_sysex_t sysex;
    };

    // pending input event (produced on the message/NRT thread)
    struct InputEvent {
        enum Type {
            Midi,
            Sysex,
            ParamValue,
            ParamMod,
            NoteExpression,
            NoteOn,
            NoteOff
        };
        Type type;
        int32_t offset; // sample offset within the block
        int32_t noteId = -1;
        int16_t portIndex = 0;
        int16_t channel = -1;
        int16_t key = -1;
        uint32_t paramId = 0;
        double value = 0; // param value / modulation amount / expression value
        MidiEvent midi;
        char *sysexData = nullptr; // heap allocated, freed by the consumer!
        int32_t sysexSize = 0;
    };
    using InputEventQueue = UnboundedMPSCQueue<InputEvent>;

    // collected output event (produced by the plugin during process())
    struct OutputEvent {
        enum Type {
            Midi,
            Sysex,
            ParamValue,
            NoteEnd
        };
        Type type = Midi;
        MidiEvent midi;
        uint32_t paramId = 0;
        double value = 0;
        int32_t noteId = -1; // NOTE_END
        int16_t channel = -1;
        int16_t key = -1;
        const char *sysexData = nullptr; // points into outSysexBuffer_!
        int32_t sysexSize = 0;
    };

    // audio-thread side of the input event list
    struct InputEvents;
    // audio-thread side of the output event list
    struct OutputEvents;

    void doActivate();
    void doDeactivate();
    void collectInputEvents(int numSamples);
    void handleOutputEvents();
    void dispatchOutputEvent(const OutputEvent& event) const;

    const void *getExt(const char *id) const; // plugin extension helper

    // editor
    bool checkEditor() const;
    bool checkEditorResizable();
    bool createGuiLazy();

    // NB: factory_ must be the first member, so it gets destructed last!
    IFactory::const_ptr factory_; // keep alive!
    PluginDesc::const_ptr info_;
    CLAPFactory& clapFactory_;

    clap_host_t host_;
    const clap_plugin_t *plugin_ = nullptr;
    // plugin extensions
    const clap_plugin_audio_ports_t *audioPorts_ = nullptr;
    const clap_plugin_note_ports_t *notePorts_ = nullptr;
    const clap_plugin_params_t *params_ = nullptr;
    const clap_plugin_latency_t *latency_ = nullptr;
    const clap_plugin_gui_t *gui_ = nullptr;
    const clap_plugin_timer_support_t *timerSupport_ = nullptr;
    const clap_plugin_posix_fd_support_t *fdSupport_ = nullptr;
    const clap_plugin_state_t *state_ = nullptr;

    // state
    bool active_ = false;
    bool processing_ = false;
    double sampleRate_ = 44100;
    uint32_t maxBlockSize_ = 64;
    Bypass bypass_ = Bypass::Off;
    ProcessMode mode_ = ProcessMode::Realtime;
    int64_t steadyTime_ = 0;

    // parameters
    std::vector<clap_id> paramIds_; // index -> param id
    std::unordered_map<clap_id, int> paramIndexMap_; // param id -> index
    std::unordered_map<clap_id, std::pair<double, double>> paramRange_; // param id -> plain value range
    std::unique_ptr<std::atomic<float>[]> paramCache_;
    // Pd works with normalized (0..1) parameter values, while CLAP parameter
    // values are plain values in [min_value, max_value].
    double normToPlain(int index, double value) const;
    double plainToNorm(int index, double value) const;

    // audio buffers (preallocated)
    std::vector<clap_audio_buffer_t> audioInputs_;
    std::vector<clap_audio_buffer_t> audioOutputs_;

    // transport event passed to process()
    clap_event_transport_t transportEvent_;

    // event list adapters passed to process()
    InputEvents *inputEventsList_ = nullptr;
    OutputEvents *outputEventsList_ = nullptr;

    // input events
    static constexpr int kMaxInputEvents = 256;
    std::vector<ClapEventData> inputEvents_; // preallocated storage
    int numInputEvents_ = 0;
    std::vector<char> sysexBuffer_; // preallocated sysex storage
    size_t sysexBufferSize_ = 0;
    InputEventQueue eventQueue_;

    // output events
    static constexpr int kMaxOutputEvents = 64;
    std::vector<OutputEvent> outputEvents_; // preallocated storage
    int numOutputEvents_ = 0;
    std::vector<char> outSysexBuffer_; // preallocated sysex storage
    size_t outSysexBufferSize_ = 0;

    // transport
    struct {
        std::atomic<double> tempo {120.0};
        std::atomic<int> timeSigNum {4};
        std::atomic<int> timeSigDenom {4};
        std::atomic<bool> playing {false};
        std::atomic<bool> recording {false};
        std::atomic<bool> cycleActive {false};
        std::atomic<double> cycleStart {0.0};
        std::atomic<double> cycleEnd {0.0};
        std::atomic<double> position {0.0};
    } transport_;

    IPluginListener* listener_ = nullptr;

    // editor
    bool editorOpen_ = false;
    bool guiCreated_ = false;
    bool guiFloating_ = false; // plug-in manages its own window (fallback)
    IWindow::ptr window_;

    // active plugin timers: timer id -> token
    struct TimerToken {
        CLAPPlugin *plugin;
        clap_id timerId;

        static void fire(void *user){
            auto token = static_cast<TimerToken *>(user);
            token->plugin->fireTimer(token->timerId);
        }
    };
    std::unordered_map<clap_id, TimerToken *> timerTokens_;
    // active plugin event fds: fd -> token
    struct FdToken {
        CLAPPlugin *plugin;
        int fd;
        static void fire(int fd, void *user){
            auto token = static_cast<FdToken *>(user);
            token->plugin->fireFdEvent(token->fd);
        }
    };
    std::unordered_map<int, FdToken *> fdTokens_;

    // one-shot delayed parameter cache refresh (see scheduleParamRefresh())
    struct ParamRefreshTimer {
        CLAPPlugin *plugin;
        int countdown;
        static void fire(void *user);
    };
    ParamRefreshTimer *paramRefresh_ = nullptr;
    void finishParamRefresh(ParamRefreshTimer *timer);

    // pending plugin->host requests, served by pumpPluginEvents()
    mutable std::atomic<bool> mainThreadCallbackPending_{false};
    mutable std::atomic<bool> paramsFlushPending_{false};

    // host-assigned note ids (CLAP note on/off events). Only accessed on the
    // message thread (where sendMidiEvent() is called).
    int32_t nextNoteId_ = 0;
    // (channel << 8 | key) -> stack of active note ids (most recent last)
    std::unordered_map<int32_t, std::vector<int32_t>> activeNotes_;
    // must be called on a non-audio thread!
    void pumpPluginEvents() const;
    void doFlushParams() const;

    // output events collected by clap_plugin_params.flush() (non-RT thread);
    // we can't reuse the process() event storage because it would race with
    // the audio thread
    struct FlushEvents {
        CLAPPlugin& plugin;
        clap_output_events_t list;
        std::vector<OutputEvent> events;

        explicit FlushEvents(CLAPPlugin& p)
            : plugin(p)
        {
            list.ctx = this;
            list.try_push = &tryPush;
        }

        static bool CLAP_ABI tryPush(const clap_output_events *l,
                                     const clap_event_header_t *event);
        bool tryFlushEvent(const clap_event_header_t *event);
    };
    FlushEvents *flushEvents_ = nullptr;
};

} // vst

#endif // USE_CLAP
