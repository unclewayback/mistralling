#include "CLAPPlugin.h"

#include "FileUtils.h"
#include "Log.h"
#include "MiscUtils.h"
#include "Sync.h"

#if USE_CLAP

#include <algorithm>
#include <cassert>
#include <cstring>
#include <memory>

namespace vst {

namespace {

// host callbacks

// delayed parameter cache refresh after state loads
static constexpr int kParamRefreshInterval = 50; // ms
static constexpr int kParamRefreshTicks = 4; // total window: 200 ms

void CLAP_ABI hostLog(const struct clap_host *host, clap_log_severity severity,
                      const char *msg){
    int level = LOG_LEVEL_ERROR;
    switch (severity){
    case CLAP_LOG_DEBUG:
        level = LOG_LEVEL_DEBUG;
        break;
    case CLAP_LOG_INFO:
        level = LOG_LEVEL_INFO;
        break;
    case CLAP_LOG_WARNING:
    case CLAP_LOG_HOST_MISBEHAVING:
        level = LOG_LEVEL_WARNING;
        break;
    default:
        level = LOG_LEVEL_ERROR;
        break;
    }
    vst::logMessage(level, msg);
}

// resize the host window from an arbitrary (plugin) thread
struct GuiResizeCmd {
    IWindow *window;
    int width;
    int height;
};

void resizeWindow(void *user){
    auto cmd = static_cast<GuiResizeCmd *>(user);
    cmd->window->resize(cmd->width, cmd->height);
    delete cmd;
}

void CLAP_ABI hostResizeHintsChanged(const struct clap_host *host){
    LOG_DEBUG("CLAPPlugin: resize hints changed");
}

bool CLAP_ABI hostRequestResize(const struct clap_host *host, uint32_t width,
                                uint32_t height){
    auto plugin = (IPlugin *)host->host_data;
    auto window = plugin->getWindow();
    if (window){
        if (UIThread::isCurrentThread()){
            window->resize(width, height);
        } else {
            UIThread::callAsync(&resizeWindow,
                                new GuiResizeCmd { window, (int)width, (int)height });
        }
    }
    return true;
}

bool CLAP_ABI hostRequestShow(const struct clap_host *host){
    LOG_DEBUG("CLAPPlugin: plugin requested to show the GUI");
    // for embedded windows showing/hiding is managed by the host
    return true;
}

bool CLAP_ABI hostRequestHide(const struct clap_host *host){
    LOG_DEBUG("CLAPPlugin: plugin requested to hide the GUI");
    return true;
}

void CLAP_ABI hostClosed(const struct clap_host *host, bool wasDestroyed){
    LOG_DEBUG("CLAPPlugin: GUI closed by plugin (destroyed: " << wasDestroyed << ")");
    auto plugin = (CLAPPlugin *)host->host_data;
    plugin->onGuiClosed(wasDestroyed);
}

bool CLAP_ABI hostRegisterTimer(const struct clap_host *host, uint32_t periodMs,
                                clap_id *timerId){
    auto plugin = (CLAPPlugin *)host->host_data;
    return plugin->registerTimer(*timerId, periodMs);
}

bool CLAP_ABI hostUnregisterTimer(const struct clap_host *host, clap_id timerId){
    auto plugin = (CLAPPlugin *)host->host_data;
    plugin->unregisterTimer(timerId);
    return true;
}

bool CLAP_ABI hostRegisterFd(const struct clap_host *host, int fd,
                             clap_posix_fd_flags_t flags){
    auto plugin = (CLAPPlugin *)host->host_data;
    return plugin->registerPosixFd(fd, flags);
}

bool CLAP_ABI hostModifyFd(const struct clap_host *host, int fd,
                           clap_posix_fd_flags_t flags){
    auto plugin = (CLAPPlugin *)host->host_data;
    return plugin->modifyPosixFd(fd, flags);
}

bool CLAP_ABI hostUnregisterFd(const struct clap_host *host, int fd){
    auto plugin = (CLAPPlugin *)host->host_data;
    plugin->unregisterPosixFd(fd);
    return true;
}

void CLAP_ABI hostStateMarkDirty(const struct clap_host *host){
    LOG_DEBUG("CLAPPlugin: plugin state is dirty");
}

void CLAP_ABI hostParamsRescan(const struct clap_host *host,
                               clap_param_rescan_flags flags){
    auto plugin = (CLAPPlugin *)host->host_data;
    if (flags & CLAP_PARAM_RESCAN_VALUES){
        // refresh the cached parameter values (e.g. after a state load)
        plugin->updateParamCache();
        // JUCE based plug-ins apply the new values asynchronously, so
        // schedule a few delayed refreshes as well
        plugin->scheduleParamRefresh();
    }
    if (flags & CLAP_PARAM_RESCAN_INFO){
        // parameter metadata changed (e.g. after a preset load). We
        // deliberately keep the parameter list from plugin load time:
        // re-enumerating could change parameter indices, which would
        // break existing patches.
        LOG_DEBUG("CLAPPlugin: ignoring parameter info rescan");
    }
    if (flags & ~(CLAP_PARAM_RESCAN_VALUES | CLAP_PARAM_RESCAN_TEXT
                  | CLAP_PARAM_RESCAN_INFO)){
        LOG_WARNING("CLAPPlugin: unsupported parameter rescan flags: "
                    << flags);
    }
}

void CLAP_ABI hostParamsClear(const struct clap_host *host, clap_id paramId,
                              clap_param_clear_flags flags){
    LOG_DEBUG("CLAPPlugin: clear parameter " << paramId << " (flags: " << flags << ")");
}

void CLAP_ABI hostParamsRequestFlush(const struct clap_host *host){
    auto plugin = (CLAPPlugin *)host->host_data;
    plugin->onParamsFlushRequest();
}

const void *CLAP_ABI hostGetExtension(const struct clap_host *host, const char *id){
    if (!strcmp(id, CLAP_EXT_LOG)){
        static const clap_host_log_t log = { hostLog };
        return &log;
    }
    if (!strcmp(id, CLAP_EXT_GUI)){
        static const clap_host_gui_t gui = {
            &hostResizeHintsChanged,
            &hostRequestResize,
            &hostRequestShow,
            &hostRequestHide,
            &hostClosed
        };
        return &gui;
    }
    if (!strcmp(id, CLAP_EXT_TIMER_SUPPORT)){
        static const clap_host_timer_support_t timer = {
            &hostRegisterTimer,
            &hostUnregisterTimer
        };
        return &timer;
    }
    if (!strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT)){
        static const clap_host_posix_fd_support_t fd = {
            &hostRegisterFd,
            &hostModifyFd,
            &hostUnregisterFd
        };
        return &fd;
    }
    if (!strcmp(id, CLAP_EXT_STATE)){
        static const clap_host_state_t state = {
            &hostStateMarkDirty
        };
        return &state;
    }
    if (!strcmp(id, CLAP_EXT_PARAMS)){
        static const clap_host_params_t params = {
            &hostParamsRescan,
            &hostParamsClear,
            &hostParamsRequestFlush
        };
        return &params;
    }
    return nullptr;
}

void CLAP_ABI hostRequestRestart(const struct clap_host *host){
    LOG_DEBUG("CLAPPlugin: plugin requested restart");
}

void CLAP_ABI hostRequestProcess(const struct clap_host *host){
    LOG_DEBUG("CLAPPlugin: plugin requested process");
}

void CLAP_ABI hostRequestCallback(const struct clap_host *host){
    auto plugin = (CLAPPlugin *)host->host_data;
    plugin->onRequestCallback();
}

} // anonymous namespace

/*///////////////////// CLAPFactory /////////////////////*/

CLAPFactory::CLAPFactory(const std::string& path, bool probe)
    : PluginFactory(path)
{
    if (probe){
        doLoad();
    }
}

CLAPFactory::~CLAPFactory(){
    if (entry_ && initialized_){
        entry_->deinit();
    }
}

void CLAPFactory::doLoad(){
    // TODO: optimize with double checked locking?
    static Mutex gLoaderLock;
    std::lock_guard lock(gLoaderLock);

    if (!entry_){
        auto module = IModule::load(path_); // throws on failure

        entry_ = module->getFnPtr<const clap_plugin_entry_t *>("clap_entry");
        if (!entry_){
            throw Error(Error::ModuleError, "Couldn't find entry point (not a CLAP plugin?)");
        }
        if (!clap_version_is_compatible(entry_->clap_version)){
            throw Error(Error::ModuleError, "Incompatible CLAP version");
        }
        if (!entry_->init(path_.c_str())){
            throw Error(Error::ModuleError, "Couldn't initialize CLAP module");
        }
        initialized_ = true;

        clapFactory_ = (const clap_plugin_factory_t *)entry_->get_factory(CLAP_PLUGIN_FACTORY_ID);
        if (!clapFactory_){
            throw Error(Error::ModuleError, "Couldn't get CLAP plugin factory");
        }
        // map plugin names to indices
        auto numPlugins = clapFactory_->get_plugin_count(clapFactory_);
        subPlugins_.clear();
        subPluginMap_.clear();
        for (uint32_t i = 0; i < numPlugins; ++i){
            auto desc = clapFactory_->get_plugin_descriptor(clapFactory_, i);
            if (desc && desc->name){
                subPlugins_.push_back(PluginDesc::SubPlugin { desc->name, (int)i });
                subPluginMap_[desc->name] = i;
            }
        }
        // done
        module_ = std::move(module);
    }
}

const clap_plugin_descriptor_t *CLAPFactory::getDescriptor(uint32_t index) const {
    return clapFactory_->get_plugin_descriptor(clapFactory_, index);
}

const clap_plugin_t *CLAPFactory::createPlugin(const clap_host_t *host,
                                               const char *pluginId) const {
    return clapFactory_->create_plugin(clapFactory_, host, pluginId);
}

std::unique_ptr<IPlugin> CLAPFactory::create(const std::string& name, bool editor) const {
    const_cast<CLAPFactory *>(this)->doLoad(); // lazy loading

    if (plugins_.empty()){
        throw Error(Error::ModuleError, "Factory doesn't have any plugin(s)");
    }
    // find plugin desc
    auto it = pluginMap_.find(name);
    if (it == pluginMap_.end()){
        throw Error(Error::ModuleError, "Can't find (sub)plugin '" + name + "'");
    }
    auto desc = it->second;
    // find plugin index
    auto it2 = subPluginMap_.find(name);
    if (it2 == subPluginMap_.end()){
        throw Error(Error::ModuleError, "Can't find index for (sub)plugin '" + name + "'");
    }
    auto index = it2->second;

    return std::make_unique<CLAPPlugin>(*const_cast<CLAPFactory *>(this), index,
                                        shared_from_this(), desc, editor);
}

PluginDesc::const_ptr CLAPFactory::probePlugin(int id) const {
    const_cast<CLAPFactory *>(this)->doLoad(); // lazy loading

    if (subPlugins_.empty()){
        throw Error(Error::ModuleError, "Factory doesn't have any plugin(s)");
    }

    // if the module contains a single plugin, we don't have to enumerate subplugins!
    if (id < 0){
        if (subPlugins_.size() > 1){
            // only write list of subplugins
            auto desc = std::make_shared<PluginDesc>(nullptr);
            desc->subPlugins = subPlugins_;
            return desc;
        } else {
            id = subPlugins_[0].id; // grab the first (and only) plugin
        }
    }

    // create (sub)plugin
    auto plugin = std::make_unique<CLAPPlugin>(*const_cast<CLAPFactory *>(this), id,
                                               shared_from_this(), nullptr, false);
    return plugin->getInfo();
}

/*///////////////////// CLAPPlugin /////////////////////*/

struct CLAPPlugin::InputEvents {
    CLAPPlugin& plugin;
    clap_input_events_t list;

    explicit InputEvents(CLAPPlugin& p)
        : plugin(p)
    {
        list.ctx = this;
        list.size = &size;
        list.get = &get;
    }

    static uint32_t CLAP_ABI size(const clap_input_events *l){
        auto self = (InputEvents *)l->ctx;
        return (uint32_t)self->plugin.numInputEvents_;
    }

    static const clap_event_header_t *CLAP_ABI get(const clap_input_events *l,
                                                   uint32_t index){
        auto self = (InputEvents *)l->ctx;
        if (index < (uint32_t)self->plugin.numInputEvents_){
            return &self->plugin.inputEvents_[index].header;
        }
        return nullptr;
    }
};

struct CLAPPlugin::OutputEvents {
    CLAPPlugin& plugin;
    clap_output_events_t list;

    explicit OutputEvents(CLAPPlugin& p)
        : plugin(p)
    {
        list.ctx = this;
        list.try_push = &tryPush;
    }

    static bool CLAP_ABI tryPush(const clap_output_events *l,
                                 const clap_event_header_t *event);

    bool tryPushEvent(const clap_event_header_t *event);
};

bool CLAPPlugin::OutputEvents::tryPush(const clap_output_events *list,
                                       const clap_event_header_t *event){
    auto self = (OutputEvents *)list->ctx;
    return self->tryPushEvent(event);
}

bool CLAPPlugin::OutputEvents::tryPushEvent(const clap_event_header_t *event){
    if (plugin.numOutputEvents_ >= kMaxOutputEvents){
        return false; // drop (out of capacity)
    }
    OutputEvent out;
    switch (event->type){
    case CLAP_EVENT_MIDI:
    {
        auto midi = (const clap_event_midi_t *)event;
        out.type = OutputEvent::Midi;
        out.midi = MidiEvent(midi->data[0], midi->data[1], midi->data[2],
                             midi->header.time);
        break;
    }
    case CLAP_EVENT_MIDI_SYSEX:
    {
        auto sysex = (const clap_event_midi_sysex_t *)event;
        if (plugin.outSysexBufferSize_ + sysex->size > plugin.outSysexBuffer_.size()){
            return false; // drop (out of capacity)
        }
        memcpy(plugin.outSysexBuffer_.data() + plugin.outSysexBufferSize_,
               sysex->buffer, sysex->size);
        out.type = OutputEvent::Sysex;
        out.sysexData = plugin.outSysexBuffer_.data() + plugin.outSysexBufferSize_;
        out.sysexSize = sysex->size;
        plugin.outSysexBufferSize_ += sysex->size;
        break;
    }
    case CLAP_EVENT_PARAM_VALUE:
    {
        auto param = (const clap_event_param_value_t *)event;
        out.type = OutputEvent::ParamValue;
        out.paramId = param->param_id;
        out.value = param->value;
        break;
    }
    case CLAP_EVENT_NOTE_END:
    {
        auto note = (const clap_event_note_t *)event;
        out.type = OutputEvent::NoteEnd;
        out.noteId = note->note_id;
        out.channel = note->channel;
        out.key = note->key;
        break;
    }
    default:
        LOG_DEBUG("CLAPPlugin: ignoring output event type " << event->type);
        return true;
    }
    plugin.outputEvents_[plugin.numOutputEvents_++] = out;
    return true;
}

/*///////////////////// CLAPPlugin::FlushEvents /////////////////////*/

// empty input event list passed to clap_plugin_params.flush()

uint32_t CLAP_ABI emptyInputEventsSize(const struct clap_input_events *){
    return 0;
}

const clap_event_header_t *CLAP_ABI emptyInputEventsGet(
    const struct clap_input_events *, uint32_t){
    return nullptr;
}

const clap_input_events_t& emptyInputEvents(){
    static const clap_input_events_t list = {
        nullptr, &emptyInputEventsSize, &emptyInputEventsGet
    };
    return list;
}

bool CLAPPlugin::FlushEvents::tryPush(const clap_output_events *l,
                                      const clap_event_header_t *event){
    auto self = (FlushEvents *)l->ctx;
    return self->tryFlushEvent(event);
}

bool CLAPPlugin::FlushEvents::tryFlushEvent(const clap_event_header_t *event){
    OutputEvent out;
    switch (event->type){
    case CLAP_EVENT_PARAM_VALUE:
    {
        auto param = (const clap_event_param_value_t *)event;
        out.type = OutputEvent::ParamValue;
        out.paramId = param->param_id;
        out.value = param->value;
        break;
    }
    case CLAP_EVENT_MIDI:
    {
        auto midi = (const clap_event_midi_t *)event;
        out.type = OutputEvent::Midi;
        out.midi = MidiEvent(midi->data[0], midi->data[1], midi->data[2],
                             midi->header.time);
        break;
    }
    default:
        LOG_DEBUG("CLAPPlugin: ignoring output event type " << event->type
                  << " during flush");
        return true;
    }
    try {
        events.push_back(out);
    } catch (const std::exception&){
        return false;
    }
    return true;
}

/*///////////////////// CLAPPlugin ////////////////////*/

CLAPPlugin::CLAPPlugin(CLAPFactory& factory, uint32_t index,
                       IFactory::const_ptr f, PluginDesc::const_ptr desc,
                       bool editor)
    : info_(std::move(desc)), factory_(std::move(f)), clapFactory_(factory)
{
    // setup host
    host_.clap_version = CLAP_VERSION_INIT;
    host_.host_data = this;
    host_.name = "vstplugin~";
    host_.vendor = "IEM";
    host_.url = "https://iem.at";
    host_.version = getVersionString();
    host_.get_extension = &hostGetExtension;
    host_.request_restart = &hostRequestRestart;
    host_.request_process = &hostRequestProcess;
    host_.request_callback = &hostRequestCallback;

    // are we probing?
    auto newInfo = !info_ ? std::make_shared<PluginDesc>(factory_) : nullptr;

    auto descriptor = clapFactory_.getDescriptor(index);
    if (!descriptor){
        throw Error(Error::PluginError, "Couldn't get plugin descriptor!");
    }

    // NB: the host window must exist before init() so the plugin can
    // register timers (e.g. for the GUI event loop)! Don't call checkEditor()
    // because it would create the GUI.
    if (editor && info_ && info_->editor()){
        window_ = IWindow::create(*this);
    }

    // create plugin
    LOG_DEBUG("CLAPPlugin: create plugin");
    plugin_ = clapFactory_.createPlugin(&host_, descriptor->id);
    if (!plugin_){
        throw Error(Error::PluginError, "Couldn't create CLAP plugin");
    }
    if (!plugin_->init(plugin_)){
        plugin_->destroy(plugin_);
        plugin_ = nullptr;
        throw Error(Error::PluginError, "Couldn't initialize CLAP plugin");
    }

    // query extensions
    audioPorts_ = (const clap_plugin_audio_ports_t *)getExt(CLAP_EXT_AUDIO_PORTS);
    notePorts_ = (const clap_plugin_note_ports_t *)getExt(CLAP_EXT_NOTE_PORTS);
    params_ = (const clap_plugin_params_t *)getExt(CLAP_EXT_PARAMS);
    latency_ = (const clap_plugin_latency_t *)getExt(CLAP_EXT_LATENCY);
    gui_ = (const clap_plugin_gui_t *)getExt(CLAP_EXT_GUI);
    state_ = (const clap_plugin_state_t *)getExt(CLAP_EXT_STATE);

    // fill info
    if (newInfo){
        newInfo->setCLAPID(descriptor->id);
        newInfo->name = descriptor->name ? descriptor->name : "unnamed";
        newInfo->vendor = descriptor->vendor ? descriptor->vendor : "";
        newInfo->version = descriptor->version ? descriptor->version : "";
        newInfo->sdkVersion = "CLAP";
        // category: join the feature list
        if (descriptor->features){
            bool first = true;
            for (auto feature = descriptor->features; *feature; ++feature){
                if (!first){
                    newInfo->category += " ";
                }
                newInfo->category += *feature;
                first = false;
            }
        }

        // audio busses
        auto collectBusses = [&](bool isInput) {
            std::vector<PluginDesc::Bus> result;
            if (audioPorts_){
                auto count = audioPorts_->count(plugin_, isInput);
                for (uint32_t i = 0; i < count; ++i){
                    clap_audio_port_info_t portInfo;
                    if (audioPorts_->get(plugin_, i, isInput, &portInfo)){
                        PluginDesc::Bus bus;
                        bus.numChannels = portInfo.channel_count;
                        bus.label = portInfo.name;
                        result.push_back(std::move(bus));
                    }
                }
            }
            return result;
        };
        newInfo->inputs = collectBusses(true);
        newInfo->outputs = collectBusses(false);

        // MIDI in/out
        auto hasMidiDialect = [&](bool isInput) -> bool {
            if (!notePorts_){
                return false;
            }
            auto count = notePorts_->count(plugin_, isInput);
            for (uint32_t i = 0; i < count; ++i){
                clap_note_port_info_t portInfo;
                if (notePorts_->get(plugin_, i, isInput, &portInfo)){
                    if (portInfo.supported_dialects & CLAP_NOTE_DIALECT_MIDI){
                        return true;
                    }
                }
            }
            return false;
        };
        bool midiInput = hasMidiDialect(true);
        bool midiOutput = hasMidiDialect(false);

        bool isSynth = newInfo->category.find("instrument") != std::string::npos;

        uint32_t flags = 0;
        flags |= checkEditor() * PluginDesc::HasEditor;
        flags |= isSynth * PluginDesc::IsSynth;
        flags |= PluginDesc::SinglePrecision; // Phase 1: single precision only
        flags |= midiInput * PluginDesc::MidiInput;
        flags |= midiOutput * PluginDesc::MidiOutput;
        flags |= checkEditorResizable() * PluginDesc::EditorResizable;
        newInfo->flags = flags;

        // parameters
        if (params_){
            auto numParameters = params_->count(plugin_);
            for (uint32_t i = 0; i < numParameters; ++i){
                clap_param_info_t paramInfo;
                if (params_->get_info(plugin_, i, &paramInfo)){
                    if (paramInfo.flags & CLAP_PARAM_IS_HIDDEN){
                        continue;
                    }
                    PluginDesc::Param param;
                    param.name = paramInfo.name;
                    param.label = paramInfo.module; // LATER: combine module + name
                    param.id = paramInfo.id;
                    param.automatable = !(paramInfo.flags & CLAP_PARAM_IS_READONLY);
                    // remember the plain value range for (de)normalization
                    paramRange_[param.id] = { paramInfo.min_value,
                                              paramInfo.max_value };
                    param.minPlain = paramInfo.min_value;
                    param.maxPlain = paramInfo.max_value;
                    newInfo->addParameter(std::move(param));
                } else {
                    LOG_ERROR("CLAPPlugin: couldn't get parameter info!");
                }
            }
        }
        info_ = newInfo;
    }

    // setup parameter cache
    int numParams = info().numParameters();
    if (numParams > 0){
        paramCache_.reset(new std::atomic<float>[numParams]{}); // !
        paramIds_.reserve(numParams);
        for (int i = 0; i < numParams; ++i){
            auto& param = info().parameters[i];
            auto id = param.id;
            paramIds_.push_back(id);
            paramIndexMap_[id] = i;
            // plain value range from the (probed) plugin description; this
            // is the only source when we didn't enumerate the parameters
            // ourselves (i.e. the description came from the probe cache).
            // NB: 0/0 means the range is unknown (stale cache entry)
            if (param.maxPlain > param.minPlain){
                paramRange_[id] = { param.minPlain, param.maxPlain };
            }
            double value = 0;
            if (params_ && params_->get_value(plugin_, id, &value)){
                // CLAP reports plain values - store normalized
                paramCache_[i].store(plainToNorm(i, value),
                                     std::memory_order_relaxed);
            }
        }
    }

    // preallocate audio busses with their default channel counts
    audioInputs_.resize(info().numInputs());
    for (size_t i = 0; i < audioInputs_.size(); ++i){
        audioInputs_[i].channel_count = info().inputs[i].numChannels;
    }
    audioOutputs_.resize(info().numOutputs());
    for (size_t i = 0; i < audioOutputs_.size(); ++i){
        audioOutputs_[i].channel_count = info().outputs[i].numChannels;
    }

    // preallocate event buffers
    inputEvents_.resize(kMaxInputEvents);
    outputEvents_.resize(kMaxOutputEvents);
    sysexBuffer_.resize(4096);
    outSysexBuffer_.resize(8192);
    inputEventsList_ = new InputEvents(*this);
    outputEventsList_ = new OutputEvents(*this);
    flushEvents_ = new FlushEvents(*this);

    // setup transport event
    memset(&transportEvent_, 0, sizeof(transportEvent_));
    transportEvent_.header.size = sizeof(clap_event_transport_t);
    transportEvent_.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    transportEvent_.header.type = CLAP_EVENT_TRANSPORT;

    LOG_DEBUG("CLAPPlugin: initialized");
}

CLAPPlugin::~CLAPPlugin(){
    // unregister plugin timers first, while the window is still alive!
    for (auto& it : timerTokens_){
        if (window_){
            window_->unregisterTimer(it.second);
        }
        delete it.second;
    }
    timerTokens_.clear();
    // and plugin fds
    for (auto& it : fdTokens_){
        if (window_){
            window_->unregisterEventHandler(it.second);
        }
        delete it.second;
    }
    fdTokens_.clear();
    if (paramRefresh_){
        if (window_){
            window_->unregisterTimer(paramRefresh_);
        }
        delete paramRefresh_;
        paramRefresh_ = nullptr;
    }
    // close the editor first, while the plugin is still alive!
    window_ = nullptr;
    closeEditor();
    suspend();
    doDeactivate();
    if (plugin_){
        LOG_DEBUG("CLAPPlugin: destroy plugin");
        plugin_->destroy(plugin_);
    }
    delete inputEventsList_;
    delete outputEventsList_;
    delete flushEvents_;
    LOG_DEBUG("CLAPPlugin: deinitialized");
}

const void *CLAPPlugin::getExt(const char *id) const {
    return plugin_->get_extension(plugin_, id);
}

void CLAPPlugin::doActivate(){
    if (!active_){
        if (plugin_->activate(plugin_, sampleRate_, 1, maxBlockSize_)){
            active_ = true;
        } else {
            LOG_ERROR("CLAPPlugin: couldn't activate plugin");
        }
    }
}

void CLAPPlugin::doDeactivate(){
    if (active_){
        plugin_->deactivate(plugin_);
        active_ = false;
    }
}

void CLAPPlugin::setupProcessing(double sampleRate, int maxBlockSize,
                                 ProcessPrecision precision, ProcessMode mode){
    LOG_DEBUG("CLAPPlugin: setupProcessing (sr: " << sampleRate
              << ", blocksize: " << maxBlockSize << ")");
    if (sampleRate <= 0){
        LOG_ERROR("CLAPPlugin::setupProcessing: sample rate must be greater than 0!");
        sampleRate = 44100;
    }
    if (maxBlockSize <= 0){
        LOG_ERROR("CLAPPlugin::setupProcessing: block size must be greater than 0!");
        maxBlockSize = 64;
    }
    sampleRate_ = sampleRate;
    maxBlockSize_ = maxBlockSize;
    mode_ = mode;
    // (re)activate on the next resume()
    suspend();
    doDeactivate();
}

void CLAPPlugin::process(ProcessData& data){
    if (bypass_ != Bypass::Off || !processing_){
        // Phase 1: simple host-side bypass
        bypass(data);
        return;
    }
    // collect input events
    collectInputEvents(data.numSamples);
    // prepare audio buffers
    for (int i = 0; i < data.numInputs; ++i){
        auto& bus = audioInputs_[i];
        bus.data32 = data.inputs[i].channelData32;
        bus.data64 = nullptr;
    }
    for (int i = 0; i < data.numOutputs; ++i){
        auto& bus = audioOutputs_[i];
        bus.data32 = data.outputs[i].channelData32;
        bus.data64 = nullptr;
    }
    // prepare transport
    auto& t = transportEvent_;
    t.header.time = 0;
    t.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE
            | CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
    if (transport_.playing){
        t.flags |= CLAP_TRANSPORT_IS_PLAYING;
    }
    if (transport_.recording){
        t.flags |= CLAP_TRANSPORT_IS_RECORDING;
    }
    if (transport_.cycleActive){
        t.flags |= CLAP_TRANSPORT_IS_LOOP_ACTIVE;
    }
    t.song_pos_beats = transport_.position;
    t.tempo = transport_.tempo;
    t.tempo_inc = 0;
    t.loop_start_beats = transport_.cycleStart;
    t.loop_end_beats = transport_.cycleEnd;
    t.bar_start = 0;
    t.bar_number = 0;
    t.tsig_num = transport_.timeSigNum;
    t.tsig_denom = transport_.timeSigDenom;
    // process
    clap_process_t process;
    process.steady_time = steadyTime_;
    process.frames_count = data.numSamples;
    process.transport = &transportEvent_;
    process.audio_inputs = audioInputs_.data();
    process.audio_inputs_count = audioInputs_.size();
    process.audio_outputs = audioOutputs_.data();
    process.audio_outputs_count = audioOutputs_.size();
    process.in_events = &inputEventsList_->list;
    process.out_events = &outputEventsList_->list;
    auto status = plugin_->process(plugin_, &process);
    if (status == CLAP_PROCESS_ERROR){
        LOG_ERROR("CLAPPlugin: process() failed!");
    }
    steadyTime_ += data.numSamples;
    // handle outgoing events
    handleOutputEvents();
    numInputEvents_ = 0;
    sysexBufferSize_ = 0;
}

void CLAPPlugin::collectInputEvents(int numSamples){
    numInputEvents_ = 0;
    sysexBufferSize_ = 0;
    InputEvent event;
    int count = 0;
    while (eventQueue_.pop(event)){
        // update parameter cache
        if (event.type == InputEvent::ParamValue){
            auto it = paramIndexMap_.find(event.paramId);
            if (it != paramIndexMap_.end()){
                paramCache_[it->second].store(event.value, std::memory_order_relaxed);
            }
        }
        if (count >= kMaxInputEvents){
            // drop!
            delete[] event.sysexData;
            continue;
        }
        auto& e = inputEvents_[count];
        memset(&e, 0, sizeof(e));
        int32_t time = std::min<int32_t>(std::max<int32_t>(event.offset, 0),
                                         numSamples - 1);
        switch (event.type){
        case InputEvent::Midi:
            e.header.size = sizeof(clap_event_midi_t);
            e.header.type = CLAP_EVENT_MIDI;
            e.midi.port_index = 0;
            e.midi.data[0] = event.midi.data[0];
            e.midi.data[1] = event.midi.data[1];
            e.midi.data[2] = event.midi.data[2];
            break;
        case InputEvent::Sysex:
        {
            if (sysexBufferSize_ + event.sysexSize > sysexBuffer_.size()){
                delete[] event.sysexData;
                continue; // drop (out of capacity)
            }
            memcpy(sysexBuffer_.data() + sysexBufferSize_,
                   event.sysexData, event.sysexSize);
            delete[] event.sysexData;
            e.header.size = sizeof(clap_event_midi_sysex_t);
            e.header.type = CLAP_EVENT_MIDI_SYSEX;
            e.sysex.port_index = 0;
            e.sysex.buffer = (const uint8_t *)(sysexBuffer_.data() + sysexBufferSize_);
            e.sysex.size = event.sysexSize;
            sysexBufferSize_ += event.sysexSize;
            break;
        }
        case InputEvent::ParamValue:
        {
            e.header.size = sizeof(clap_event_param_value_t);
            e.header.type = CLAP_EVENT_PARAM_VALUE;
            e.paramValue.param_id = event.paramId;
            e.paramValue.cookie = nullptr;
            e.paramValue.note_id = event.noteId;
            e.paramValue.port_index = event.portIndex;
            e.paramValue.channel = event.channel;
            e.paramValue.key = event.key;
            // event.value is normalized (from Pd); CLAP wants a plain value
            e.paramValue.value = normToPlain(paramIndexMap_[event.paramId],
                                             event.value);
            break;
        }
        case InputEvent::ParamMod:
            e.header.size = sizeof(clap_event_param_mod_t);
            e.header.type = CLAP_EVENT_PARAM_MOD;
            e.paramMod.param_id = event.paramId;
            e.paramMod.cookie = nullptr;
            e.paramMod.note_id = event.noteId;
            e.paramMod.port_index = event.portIndex;
            e.paramMod.channel = event.channel;
            e.paramMod.key = event.key;
            e.paramMod.amount = event.value;
            break;
        case InputEvent::NoteOn:
            e.header.size = sizeof(clap_event_note_t);
            e.header.type = CLAP_EVENT_NOTE_ON;
            e.note.port_index = event.portIndex;
            e.note.note_id = event.noteId;
            e.note.channel = event.channel;
            e.note.key = event.key;
            e.note.velocity = event.value;
            break;
        case InputEvent::NoteOff:
            e.header.size = sizeof(clap_event_note_t);
            e.header.type = CLAP_EVENT_NOTE_OFF;
            e.note.port_index = event.portIndex;
            e.note.note_id = event.noteId;
            e.note.channel = event.channel;
            e.note.key = event.key;
            e.note.velocity = event.value;
            break;
        case InputEvent::NoteExpression:
            e.header.size = sizeof(clap_event_note_expression_t);
            e.header.type = CLAP_EVENT_NOTE_EXPRESSION;
            e.noteExpression.expression_id = event.paramId; // expression id
            e.noteExpression.note_id = event.noteId;
            e.noteExpression.port_index = event.portIndex;
            e.noteExpression.channel = event.channel;
            e.noteExpression.key = event.key;
            e.noteExpression.value = event.value;
            break;
        default:
            continue;
        }
        e.header.time = time;
        e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        e.header.flags = CLAP_EVENT_IS_LIVE;
        count++;
    }
    numInputEvents_ = count;
    // CLAP requires events to be sorted by sample time!
    std::sort(inputEvents_.begin(), inputEvents_.begin() + count,
              [](const ClapEventData& a, const ClapEventData& b){
                  return a.header.time < b.header.time;
              });
}

void CLAPPlugin::dispatchOutputEvent(const OutputEvent& event) const {
    if (!listener_) return;
    switch (event.type){
    case OutputEvent::Midi:
        listener_->midiEvent(event.midi);
        break;
    case OutputEvent::Sysex:
        listener_->sysexEvent(SysexEvent(event.sysexData, event.sysexSize));
        break;
    case OutputEvent::ParamValue:
    {
        auto it = paramIndexMap_.find(event.paramId);
        if (it != paramIndexMap_.end()){
            // the plugin changed the parameter itself (e.g. from its
            // own GUI) - keep the cache in sync so param_get() is up
            // to date. CLAP reports plain values - normalize them.
            double value = plainToNorm(it->second, event.value);
            paramCache_[it->second].store(value,
                                          std::memory_order_relaxed);
            listener_->parameterAutomated(it->second, value);
        }
        break;
    }
    case OutputEvent::NoteEnd:
        listener_->noteEnded(event.noteId, event.channel, event.key);
        break;
    }
}

void CLAPPlugin::handleOutputEvents(){
    for (int i = 0; i < numOutputEvents_; ++i){
        dispatchOutputEvent(outputEvents_[i]);
    }
    numOutputEvents_ = 0;
    outSysexBufferSize_ = 0;
}

void CLAPPlugin::suspend(){
    if (processing_){
        plugin_->stop_processing(plugin_);
        processing_ = false;
    }
}

void CLAPPlugin::resume(){
    doActivate();
    if (active_ && !processing_){
        if (plugin_->start_processing(plugin_)){
            processing_ = true;
        } else {
            LOG_ERROR("CLAPPlugin: couldn't start processing");
        }
    }
}

void CLAPPlugin::setBypass(Bypass state){
    bypass_ = state;
}

void CLAPPlugin::setNumSpeakers(int *input, int numInputs, int *output, int numOutputs){
    // CLAP busses are fixed, we just set the channel counts (0 = inactive)
    assert(numInputs == info().numInputs());
    assert(numOutputs == info().numOutputs());
    audioInputs_.resize(numInputs);
    audioOutputs_.resize(numOutputs);
    for (int i = 0; i < numInputs; ++i){
        audioInputs_[i].channel_count = input[i];
        audioInputs_[i].latency = 0;
        audioInputs_[i].constant_mask = 0;
    }
    for (int i = 0; i < numOutputs; ++i){
        audioOutputs_[i].channel_count = output[i];
        audioOutputs_[i].latency = 0;
        audioOutputs_[i].constant_mask = 0;
    }
}

int CLAPPlugin::getLatencySamples(){
    if (active_ && latency_){
        return latency_->get(plugin_);
    }
    return 0;
}

void CLAPPlugin::setTempoBPM(double tempo){
    transport_.tempo = tempo;
}

void CLAPPlugin::setTimeSignature(int numerator, int denominator){
    transport_.timeSigNum = numerator;
    transport_.timeSigDenom = denominator;
}

void CLAPPlugin::setTransportPlaying(bool play){
    transport_.playing = play;
}

void CLAPPlugin::setTransportRecording(bool record){
    transport_.recording = record;
}

void CLAPPlugin::setTransportAutomationWriting(bool writing){
    // LATER
}

void CLAPPlugin::setTransportAutomationReading(bool reading){
    // LATER
}

void CLAPPlugin::setTransportCycleActive(bool active){
    transport_.cycleActive = active;
}

void CLAPPlugin::setTransportCycleStart(double beat){
    transport_.cycleStart = beat;
}

void CLAPPlugin::setTransportCycleEnd(double beat){
    transport_.cycleEnd = beat;
}

void CLAPPlugin::setTransportPosition(double beat){
    transport_.position = beat;
}

double CLAPPlugin::getTransportPosition() const {
    return transport_.position;
}

void CLAPPlugin::sendMidiEvent(const MidiEvent& event){
    uint8_t status = event.data[0] & 0xf0;
    int channel = event.data[0] & 0x0f;
    if (status == 0x90 && event.data[2] > 0){
        // note on: use a host-assigned note id (instead of raw MIDI) so the
        // note can be reliably addressed in note_mod/note_expr and the plugin
        // can report NOTE_END for it
        int32_t noteId = nextNoteId_++;
        activeNotes_[(channel << 8) | event.data[1]].push_back(noteId);
        if (listener_){
            listener_->noteStarted(noteId, channel, event.data[1]);
        }
        InputEvent e;
        e.type = InputEvent::NoteOn;
        e.offset = event.delta;
        e.noteId = noteId;
        e.portIndex = 0;
        e.channel = channel;
        e.key = event.data[1];
        e.value = event.data[2] * (1.0 / 127.0); // velocity
        eventQueue_.push(e);
        return;
    }
    if (status == 0x80 || (status == 0x90 && event.data[2] == 0)){
        // note off: match the most recent note on
        int32_t noteId = -1;
        auto it = activeNotes_.find((channel << 8) | event.data[1]);
        if (it != activeNotes_.end()){
            noteId = it->second.back();
            it->second.pop_back();
            if (it->second.empty()){
                activeNotes_.erase(it);
            }
        } else {
            LOG_DEBUG("CLAPPlugin: note off without matching note on");
        }
        InputEvent e;
        e.type = InputEvent::NoteOff;
        e.offset = event.delta;
        e.noteId = noteId;
        e.portIndex = 0;
        e.channel = channel;
        e.key = event.data[1];
        e.value = event.data[2] * (1.0 / 127.0); // release velocity
        eventQueue_.push(e);
        return;
    }
    // everything else: raw MIDI
    InputEvent e;
    e.type = InputEvent::Midi;
    e.offset = event.delta;
    e.midi = event;
    eventQueue_.push(e);
}

void CLAPPlugin::sendSysexEvent(const SysexEvent& event){
    auto data = new char[event.size];
    memcpy(data, event.data, event.size);
    InputEvent e;
    e.type = InputEvent::Sysex;
    e.offset = event.delta;
    e.sysexData = data;
    e.sysexSize = event.size;
    eventQueue_.push(e);
}

// Pd normalized (0..1) <-> CLAP plain value conversion. If we don't know a
// parameter's range (e.g. no params extension), assume [0, 1] (identity).
double CLAPPlugin::normToPlain(int index, double value) const {
    if (index >= 0 && index < (int)paramIds_.size()){
        auto it = paramRange_.find(paramIds_[index]);
        if (it != paramRange_.end()){
            double min = it->second.first;
            double max = it->second.second;
            if (max > min){
                return min + value * (max - min);
            }
        }
    }
    return value;
}

double CLAPPlugin::plainToNorm(int index, double value) const {
    if (index >= 0 && index < (int)paramIds_.size()){
        auto it = paramRange_.find(paramIds_[index]);
        if (it != paramRange_.end()){
            double min = it->second.first;
            double max = it->second.second;
            if (max > min){
                return (value - min) / (max - min);
            }
        }
    }
    return value;
}

void CLAPPlugin::setParameter(int index, float value, int sampleOffset){
    if (index >= 0 && index < (int)paramIds_.size()){
        InputEvent e;
        e.type = InputEvent::ParamValue;
        e.offset = sampleOffset;
        e.paramId = paramIds_[index];
        e.noteId = -1; // global parameter
        e.channel = -1;
        e.key = -1;
        e.value = value;
        eventQueue_.push(e);
    } else {
        LOG_ERROR("CLAPPlugin::setParameter: index out of range.");
    }
}

bool CLAPPlugin::setParameter(int index, std::string_view str, int sampleOffset){
    if (index >= 0 && index < (int)paramIds_.size()){
        double value = 0;
        std::string buffer(str); // text_to_value expects a null terminated string
        if (params_ && params_->text_to_value(plugin_, paramIds_[index],
                                              buffer.c_str(), &value)){
            // text_to_value returns a plain value - normalize it
            setParameter(index, plainToNorm(index, value), sampleOffset);
            return true;
        }
    }
    return false;
}

float CLAPPlugin::getParameter(int index) const {
    // serve pending plugin requests first (main-thread callbacks + parameter
    // flushes), so the value we return is up to date. All callers are on the
    // Pd message thread, which is exactly where this work has to happen.
    pumpPluginEvents();
    if (index >= 0 && index < (int)paramIds_.size()){
        return paramCache_[index].load(std::memory_order_relaxed);
    }
    return 0;
}

bool CLAPPlugin::getParameterRange(int index, double& minValue,
                                   double& maxValue) const {
    if (index >= 0 && index < (int)paramIds_.size()){
        auto it = paramRange_.find(paramIds_[index]);
        if (it != paramRange_.end()){
            minValue = it->second.first;
            maxValue = it->second.second;
            return true;
        }
    }
    return false;
}

size_t CLAPPlugin::getParameterString(int index, ParamStringBuffer& buffer) const {
    if (index >= 0 && index < (int)paramIds_.size()){
        // paramCache_ holds normalized values; value_to_text wants plain
        double value = normToPlain(index,
                paramCache_[index].load(std::memory_order_relaxed));
        if (params_ && params_->value_to_text(plugin_, paramIds_[index], value,
                                              buffer.data(), buffer.size())){
            return strlen(buffer.data());
        }
    }
    buffer[0] = 0;
    return 0;
}

void CLAPPlugin::setNoteModulation(int noteId, int channel, int key,
                                   int paramIndex, float offset){
    if (paramIndex >= 0 && paramIndex < (int)paramIds_.size()){
        InputEvent e;
        e.type = InputEvent::ParamMod;
        e.offset = 0;
        e.paramId = paramIds_[paramIndex];
        e.noteId = noteId;
        e.portIndex = 0;
        e.channel = channel;
        e.key = key;
        e.value = offset;
        eventQueue_.push(e);
    } else {
        LOG_ERROR("CLAPPlugin::setNoteModulation: param index out of range.");
    }
}

void CLAPPlugin::sendNoteExpression(int noteId, int channel, int key,
                                    int expressionId, double value){
    if (expressionId >= CLAP_NOTE_EXPRESSION_VOLUME &&
        expressionId <= CLAP_NOTE_EXPRESSION_PRESSURE){
        InputEvent e;
        e.type = InputEvent::NoteExpression;
        e.offset = 0;
        e.paramId = expressionId;
        e.noteId = noteId;
        e.portIndex = 0;
        e.channel = channel;
        e.key = key;
        e.value = value;
        eventQueue_.push(e);
    } else {
        LOG_ERROR("CLAPPlugin::sendNoteExpression: bad expression id.");
    }
}

void CLAPPlugin::setProgram(int index){
    LOG_ERROR("CLAPPlugin: programs not supported (yet)");
}

void CLAPPlugin::setProgramName(std::string_view name){
    // ignore
}

int CLAPPlugin::getProgram() const {
    return 0;
}

std::string CLAPPlugin::getProgramName() const {
    return "";
}

std::string CLAPPlugin::getProgramNameIndexed(int index) const {
    return "";
}

/*///////////////////// clap_plugin_state /////////////////////*/

// CLAP streams are pull/push based and may transfer fewer bytes than
// requested, so we wrap our memory buffers accordingly.

struct StateReadStream {
    const char *data;
    size_t size;
    size_t pos = 0;
};

int64_t CLAP_ABI stateReadStream(const struct clap_istream *stream,
                                 void *buffer, uint64_t size){
    auto ctx = (StateReadStream *)stream->ctx;
    uint64_t available = ctx->size - ctx->pos;
    uint64_t bytes = std::min<uint64_t>(size, available);
    memcpy(buffer, ctx->data + ctx->pos, bytes);
    ctx->pos += bytes;
    return (int64_t)bytes; // 0 indicates end of file
}

int64_t CLAP_ABI stateWriteStream(const struct clap_ostream *stream,
                                  const void *buffer, uint64_t size){
    auto out = (std::string *)stream->ctx;
    try {
        out->append((const char *)buffer, size);
    } catch (const std::exception& e){
        LOG_ERROR("CLAPPlugin: couldn't write state: " << e.what());
        return -1;
    }
    return (int64_t)size;
}

void CLAPPlugin::updateParamCache(){
    if (params_){
        for (size_t i = 0; i < paramIds_.size(); ++i){
            double value = 0;
            if (params_->get_value(plugin_, paramIds_[i], &value)){
                // CLAP reports plain values - store normalized
                paramCache_[i].store(plainToNorm(i, value),
                                     std::memory_order_relaxed);
            }
        }
    }
}

#define CLAP_STATE_ERROR "CLAP plugin does not support state serialization"

void CLAPPlugin::readProgramFile(const std::string& path){
    File file(path, File::READ);
    if (!file.is_open()){
        throw Error("couldn't open file " + path);
    }
    IPlugin::readProgramData(file.readAll());
}

void CLAPPlugin::readProgramData(const char *data, size_t size){
    if (!state_ || !state_->load){
        throw Error(Error::PluginError, CLAP_STATE_ERROR);
    }
    StateReadStream ctx { data, size };
    clap_istream_t stream;
    stream.ctx = &ctx;
    stream.read = &stateReadStream;
    if (!state_->load(plugin_, &stream)){
        throw Error(Error::PluginError, "couldn't restore CLAP plugin state");
    }
    LOG_DEBUG("CLAPPlugin: restored plugin state");
    // the plugin may have changed parameter values (and notified us via
    // clap_host_params.rescan(CLAP_PARAM_RESCAN_VALUES)), but refresh the
    // cache anyway, just to be sure
    updateParamCache();
    // JUCE based plug-ins apply the loaded state to their parameter objects
    // asynchronously on the UI event loop, so refresh the cache a few more
    // times with a delay to catch up
    scheduleParamRefresh();
    // serve any pending plugin requests right away
    pumpPluginEvents();
}

void CLAPPlugin::writeProgramFile(const std::string& path){
    std::string buffer;
    writeProgramData(buffer);
    File file(path, File::WRITE);
    if (!file.is_open()){
        throw Error("couldn't create file " + path);
    }
    file.write(buffer.data(), buffer.size());
}

void CLAPPlugin::writeProgramData(std::string& buffer){
    if (!state_ || !state_->save){
        throw Error(Error::PluginError, CLAP_STATE_ERROR);
    }
    buffer.clear();
    clap_ostream_t stream;
    stream.ctx = &buffer;
    stream.write = &stateWriteStream;
    if (!state_->save(plugin_, &stream)){
        throw Error(Error::PluginError, "couldn't save CLAP plugin state");
    }
    LOG_DEBUG("CLAPPlugin: saved plugin state (" << buffer.size() << " bytes)");
}

// CLAP has no bank concept, so bank methods simply alias the program methods.

void CLAPPlugin::readBankFile(const std::string& path){
    readProgramFile(path);
}

void CLAPPlugin::readBankData(const char *data, size_t size){
    readProgramData(data, size);
}

void CLAPPlugin::writeBankFile(const std::string& path){
    writeProgramFile(path);
}

void CLAPPlugin::writeBankData(std::string& buffer){
    writeProgramData(buffer);
}

#undef CLAP_STATE_ERROR

bool CLAPPlugin::checkEditor() const {
    // we support embedded X11 windows (preferred) and floating windows as a
    // fallback for plug-ins which can't be embedded
    return gui_ && (gui_->is_api_supported(plugin_, CLAP_WINDOW_API_X11, false)
                    || gui_->is_api_supported(plugin_, CLAP_WINDOW_API_X11, true));
}

bool CLAPPlugin::checkEditorResizable(){
    if (!gui_){
        return false;
    }
    bool embedded = gui_->is_api_supported(plugin_, CLAP_WINDOW_API_X11, false);
    if (!embedded && !gui_->is_api_supported(plugin_, CLAP_WINDOW_API_X11, true)){
        return false;
    }
    // can_resize() is only guaranteed to work with an existing GUI,
    // so we briefly create and destroy it.
    if (!gui_->create(plugin_, CLAP_WINDOW_API_X11, !embedded)){
        return false;
    }
    bool result = gui_->can_resize(plugin_);
    gui_->destroy(plugin_);
    return result;
}

bool CLAPPlugin::createGuiLazy(){
    if (guiCreated_){
        return true;
    }
    // prefer embedding; fall back to a floating (plug-in managed) window
    // for plug-ins which can't be embedded
    guiFloating_ = !gui_->is_api_supported(plugin_, CLAP_WINDOW_API_X11, false)
        || !gui_->create(plugin_, CLAP_WINDOW_API_X11, false);
    if (guiFloating_){
        if (!gui_->create(plugin_, CLAP_WINDOW_API_X11, true)){
            return false;
        }
    }
    guiCreated_ = true;
    return true;
}

void CLAPPlugin::openEditor(void *window){
    if (editorOpen_){
        return;
    }
    if (!gui_ || !window){
        LOG_ERROR("CLAPPlugin: couldn't open editor");
        return;
    }
    if (!createGuiLazy()){
        LOG_ERROR("CLAPPlugin: couldn't create GUI");
        return;
    }
    if (guiFloating_){
        // the plug-in manages its own top level window; we just show it
        LOG_DEBUG("CLAPPlugin: showing floating GUI");
    } else {
        clap_window_t parent;
        parent.api = CLAP_WINDOW_API_X11;
        parent.x11 = (clap_xwnd)(uintptr_t)window;
        if (!gui_->set_parent(plugin_, &parent)){
            LOG_ERROR("CLAPPlugin: couldn't embed GUI into parent window");
            gui_->destroy(plugin_);
            guiCreated_ = false;
            return;
        }
    }
    if (!gui_->show(plugin_)){
        LOG_ERROR("CLAPPlugin: couldn't show GUI");
    }
    editorOpen_ = true;
    LOG_DEBUG("CLAPPlugin: opened editor");
}

void CLAPPlugin::closeEditor(){
    if (gui_ && guiCreated_){
        gui_->destroy(plugin_);
        guiCreated_ = false;
    }
    editorOpen_ = false;
    LOG_DEBUG("CLAPPlugin: closed editor");
}

bool CLAPPlugin::getEditorRect(Rect& rect) const {
    if (!gui_){
        return false;
    }
    // CLAP requires create() before get_size(); we keep the GUI alive for
    // the subsequent openEditor() call (see the documented GUI sequence).
    if (!const_cast<CLAPPlugin *>(this)->createGuiLazy()){
        return false;
    }
    uint32_t width = 0, height = 0;
    if (gui_->get_size(plugin_, &width, &height)){
        rect.w = width;
        rect.h = height;
        return true;
    }
    return false;
}

void CLAPPlugin::updateEditor(){
    // parameter changes are already pushed to the listener via output events
}

void CLAPPlugin::checkEditorSize(int& width, int& height) const {
    if (gui_ && guiCreated_){
        uint32_t w = width, h = height;
        if (gui_->adjust_size(plugin_, &w, &h)){
            width = w;
            height = h;
        }
    }
}

void CLAPPlugin::resizeEditor(int width, int height){
    if (gui_ && guiCreated_){
        // CLAP etiquette: only pass sizes adjusted by the plugin!
        uint32_t w = width, h = height;
        gui_->adjust_size(plugin_, &w, &h);
        if (!gui_->set_size(plugin_, w, h)){
            LOG_ERROR("CLAPPlugin: couldn't resize editor");
        }
    }
}

void CLAPPlugin::onGuiClosed(bool wasDestroyed){
    if (wasDestroyed){
        guiCreated_ = false;
    }
    editorOpen_ = false;
}

bool CLAPPlugin::registerTimer(clap_id timerId, uint32_t periodMs){
    if (!window_){
        return false;
    }
    if (!timerSupport_){
        timerSupport_ = (const clap_plugin_timer_support_t *)getExt(CLAP_EXT_TIMER_SUPPORT);
        if (!timerSupport_){
            return false;
        }
    }
    auto token = new TimerToken { this, timerId };
    timerTokens_[timerId] = token;
    window_->registerTimer(periodMs, &TimerToken::fire, token);
    return true;
}

void CLAPPlugin::unregisterTimer(clap_id timerId){
    auto it = timerTokens_.find(timerId);
    if (it != timerTokens_.end()){
        if (window_){
            window_->unregisterTimer(it->second);
        }
        delete it->second;
        timerTokens_.erase(it);
    }
}

void CLAPPlugin::fireTimer(clap_id timerId){
    if (timerSupport_){
        timerSupport_->on_timer(plugin_, timerId);
    }
}

/*///////////////////// posix fd support (clap_host_posix_fd_support_t) /////*/

bool CLAPPlugin::registerPosixFd(int fd, uint32_t flags){
    if (!window_){
        return false;
    }
    // our event loop polls for readability and reports POLLIN; write/error
    // notifications are not supported
    if (!(flags & CLAP_POSIX_FD_READ)){
        LOG_WARNING("CLAPPlugin: fd " << fd
                    << ": only CLAP_POSIX_FD_READ is supported!");
        return false;
    }
    if (!fdSupport_){
        fdSupport_ = (const clap_plugin_posix_fd_support_t *)
            getExt(CLAP_EXT_POSIX_FD_SUPPORT);
        if (!fdSupport_){
            return false;
        }
    }
    if (fdTokens_.count(fd)){
        return true; // already registered
    }
    auto token = new FdToken { this, fd };
    fdTokens_[fd] = token;
    window_->registerEventHandler(fd, &FdToken::fire, token);
    LOG_DEBUG("CLAPPlugin: registered fd " << fd);
    return true;
}

bool CLAPPlugin::modifyPosixFd(int fd, uint32_t flags){
    // we always poll for readability; just verify the plugin doesn't try to
    // remove the read notification
    if (!(flags & CLAP_POSIX_FD_READ)){
        LOG_WARNING("CLAPPlugin: modify_fd without CLAP_POSIX_FD_READ "
                    "not supported (fd " << fd << ")");
        return false;
    }
    return true;
}

void CLAPPlugin::unregisterPosixFd(int fd){
    auto it = fdTokens_.find(fd);
    if (it != fdTokens_.end()){
        if (window_){
            window_->unregisterEventHandler(it->second);
        }
        delete it->second;
        fdTokens_.erase(it);
        LOG_DEBUG("CLAPPlugin: unregistered fd " << fd);
    }
}

void CLAPPlugin::fireFdEvent(int fd){
    if (fdSupport_){
        fdSupport_->on_fd(plugin_, fd, CLAP_POSIX_FD_READ);
    }
}

/*///////////////////// delayed param cache refresh /////////////////////*/

void CLAPPlugin::ParamRefreshTimer::fire(void *user){
    auto timer = static_cast<ParamRefreshTimer *>(user);
    // serve pending plugin requests first (e.g. parameter flushes queued by
    // the plugin while the loaded patch was applied on the audio thread)
    timer->plugin->pumpPluginEvents();
    // NB: we run on the UI event loop, just like the plugin's own timers.
    // This is where JUCE based plug-ins finally apply their loaded state to
    // the parameter objects, so reading the values here is safe(ish) and,
    // more importantly, actually yields the new values.
    timer->plugin->updateParamCache();
    if (--timer->countdown <= 0){
        timer->plugin->finishParamRefresh(timer);
    }
}

void CLAPPlugin::scheduleParamRefresh(){
    if (!window_){
        return; // headless: no UI event pump, nothing to wait for
    }
    if (paramRefresh_){
        paramRefresh_->countdown = kParamRefreshTicks;
        return;
    }
    paramRefresh_ = new ParamRefreshTimer { this, kParamRefreshTicks };
    window_->registerTimer(kParamRefreshInterval, &ParamRefreshTimer::fire,
                           paramRefresh_);
}

void CLAPPlugin::finishParamRefresh(ParamRefreshTimer *timer){
    if (window_){
        window_->unregisterTimer(timer);
    }
    paramRefresh_ = nullptr;
    delete timer;
}

/*///////////////////// plugin -> host request handling /////////////////////*/

// Serve pending plugin requests (clap_host.request_callback and
// clap_host_params.request_flush). JUCE based plug-ins (e.g. Surge XT) use
// clap-helpers, which queue work on request_callback, and direct-process
// plug-ins deliver their parameter changes via params.flush() instead of
// process() - both would silently never happen if we ignored the requests.
void CLAPPlugin::pumpPluginEvents() const {
    // NB: must be called on a non-audio thread! All current call sites
    // (Pd message thread via getParameter(), UI event loop via timers) are.
    if (mainThreadCallbackPending_.exchange(false)){
        if (plugin_){
            plugin_->on_main_thread(plugin_);
        }
    }
    if (paramsFlushPending_.exchange(false)){
        doFlushParams();
    }
}

void CLAPPlugin::doFlushParams() const {
    if (!params_ || !params_->flush){
        return;
    }
    flushEvents_->events.clear();
    params_->flush(plugin_, &emptyInputEvents(), &flushEvents_->list);
    for (auto& event : flushEvents_->events){
        dispatchOutputEvent(event);
    }
}

} // vst

#endif // USE_CLAP
