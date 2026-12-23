#include "axial/transport.hpp"
#include "axial/keys.hpp"
#include "axial/application.hpp"
#include "axial/web.hpp"
#include "axial/navigation.hpp"
#include "loop.hpp"
#include <boost/json.hpp>
// Older mingw-w64 headers lack C linkage guards; the Windows SDK ones have them.
extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}
#include <setupapi.h>
#include <dbt.h>
#include <psapi.h>
#include <aclapi.h>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

using namespace sn;
namespace json=boost::json;
namespace {
enum class Action : uint8_t {none,dominant,translation,rotation,faster,slower,fit,
    front,back,left,right,top,bottom,iso1,iso2,settings};
// Configuration names, in Action order. View actions are Navlib and
// 3DconnexionJS commands; the client turns its camera to the standard view.
const char* const actionNames[]={"","dominant","translation","rotation","faster","slower","fit",
    "front","back","left","right","top","bottom","iso1","iso2","settings"};
// Actions that hold a key while the button is down, like a recorded shortcut.
const std::pair<const char*,int> keyActions[]={{"escape",VK_ESCAPE},{"alt",VK_MENU},{"shift",VK_SHIFT},{"control",VK_CONTROL}};
// Modifier bits stored with a recorded shortcut (Windows virtual-key based).
enum Modifier : uint64_t {shiftKey=1,controlKey=2,altKey=4,windowsKey=8};
struct Profile {
    Settings motion;
    bool led=true;
    std::array<int,32> keys;
    std::array<uint64_t,32> modifiers{};
    std::array<Action,32> actions{};
    Profile(){keys.fill(-1);}
};
struct Configuration {std::map<std::string,Profile> profiles;WebConfiguration web;};
std::unique_ptr<WebServer> webServer;
struct Peer {
    Socket fd=INVALID_SOCKET;
    HANDLE event=nullptr;
    DWORD pid=0;
    sn::ProcessIdentity identity;
    bool foreground=false;
    bool registered=false,observe=false,injecting=false;
    Event incoming{};
    size_t readOffset=0,writeOffset=0;
    EventQueue<256> queue;
};
struct LEDOutput {
    HANDLE file;
    PHIDP_PREPARSED_DATA preparsed;
    UCHAR report;USHORT collection;USHORT length;
    std::atomic<bool> connected{true};
    std::atomic<int> state{-1};
    std::atomic<uint32_t> error{0};
    LEDOutput(HANDLE f,PHIDP_PREPARSED_DATA p,UCHAR r,USHORT c,USHORT l):report(r),collection(c),length(l){
        DuplicateHandle(GetCurrentProcess(),f,GetCurrentProcess(),&file,0,FALSE,DUPLICATE_SAME_ACCESS);preparsed=p;
    }
    ~LEDOutput(){CloseHandle(file);HidD_FreePreparsedData(preparsed);}
};
// Hardware zero calibration. 3DxWare rezeroes a device by setting vendor
// feature report 7 (usage 0xff00:0x22) to 0 while it blinks the LED, as
// captured from a SpaceNavigator.
struct RezeroOutput {
    HANDLE file;
    PHIDP_PREPARSED_DATA preparsed=nullptr;
    USHORT collection;USHORT length;
    std::atomic<bool> connected{true},busy{false};
    RezeroOutput(HANDLE f,USHORT c,USHORT l):collection(c),length(l){
        DuplicateHandle(GetCurrentProcess(),f,GetCurrentProcess(),&file,0,FALSE,DUPLICATE_SAME_ACCESS);HidD_GetPreparsedData(file,&preparsed);
    }
    ~RezeroOutput(){CloseHandle(file);if(preparsed)HidD_FreePreparsedData(preparsed);}
};
constexpr UCHAR rezeroReport=7;constexpr USAGE rezeroPage=0xff00,rezeroUsage=0x22;
struct HID {
    HANDLE file=INVALID_HANDLE_VALUE;
    std::wstring path;
    OVERLAPPED overlapped{};
    std::vector<uint8_t> buffer;
    bool sixAxisReport=false;
    Decoder decoder;
    Profile profile;
    uint32_t previousButtons=0;
    uint32_t suppressedButtons=0;
    std::shared_ptr<LEDOutput> led;
    int requestedLED=-1;
    std::shared_ptr<RezeroOutput> rezero;
    bool deviceCalibrated=false;
    bool active() const {return file!=INVALID_HANDLE_VALUE;}
};
Loop loop;
std::array<Peer,32> peers;
std::array<HID,16> hidDevices;
std::array<Event,16> virtualDevices{};
std::array<uint32_t,16> virtualButtonState{};
std::unique_ptr<Configuration> configuration;
Profile activeProfile;
std::string foregroundApp;
DWORD foregroundPID=0;
sn::ProcessIdentity foregroundIdentity;
std::string serviceUser;
void resolveForeground(Peer& peer) {
    peer.foreground=sn::belongsToApplication(peer.identity,foregroundIdentity,sn::processIdentity);
}
bool mockMode=false;
uint64_t reports=0,overflows=0,rejected=0;
uint32_t nextDevice=1;
std::string settingsPath;
json::value document;
json::object commandCatalog;
std::mutex documentMutex;

// Serial worker used for key injection and LED output, mirroring the
// independent macOS dispatch queues: neither may delay HID decoding.
class Worker {
    std::deque<std::function<void()>> work;
    std::mutex mutex;std::condition_variable ready;
    bool running=true;std::thread thread;
public:
    Worker(){thread=std::thread([this]{
        for(;;){std::function<void()> item;
            {std::unique_lock lock(mutex);ready.wait(lock,[&]{return !work.empty()||!running;});if(work.empty())return;item=std::move(work.front());work.pop_front();}
            item();
        }});}
    void post(std::function<void()> item){{std::lock_guard lock(mutex);work.push_back(std::move(item));}ready.notify_one();}
    void drain(){std::promise<void> done;auto future=done.get_future();post([&]{done.set_value();});future.wait();}
    void detach(){thread.detach();}
};
Worker* keyWorker;
Worker* outputWorker;
struct KeyWork {uint32_t device=0,buttons=0;bool release=false;std::array<int,32> keys{};std::array<uint64_t,32> modifiers{};};
std::array<KeyWork,128> keyWork;
std::atomic<size_t> keyRead{0},keyWrite{0};
std::atomic<bool> keyOverflow{false};
KeyState heldKeys;

// Runs on the output worker.
void writeLED(LEDOutput& output,bool enabled) {
    if(!output.connected.load())return;
    std::vector<char> report(output.length,0);report[0]=char(output.report);
    USAGE usage=0x4b;ULONG count=1;NTSTATUS status=HIDP_STATUS_SUCCESS;
    if(enabled)status=HidP_SetUsages(HidP_Output,0x08,output.collection,&usage,&count,output.preparsed,report.data(),ULONG(report.size()));
    if(status!=HIDP_STATUS_SUCCESS){output.error=uint32_t(status);output.state=-1;return;}
    bool ok=HidD_SetOutputReport(output.file,report.data(),ULONG(report.size()));
    if(!ok){
        // Some firmware accepts only interrupt OUT transfers.
        OVERLAPPED overlapped{};overlapped.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);DWORD written=0;
        ok=WriteFile(output.file,report.data(),DWORD(report.size()),nullptr,&overlapped)||GetLastError()==ERROR_IO_PENDING;
        if(ok&&WaitForSingleObject(overlapped.hEvent,500)!=WAIT_OBJECT_0){CancelIoEx(output.file,&overlapped);ok=false;}
        if(ok)ok=GetOverlappedResult(output.file,&overlapped,&written,TRUE);else GetOverlappedResult(output.file,&overlapped,&written,TRUE);
        CloseHandle(overlapped.hEvent);
    }
    output.error=ok?0:GetLastError();output.state=ok?int(enabled):-1;
}
void setLED(HID& hid,bool enabled) {
    if(!hid.led||hid.requestedLED==int(enabled))return;
    hid.requestedLED=enabled;auto output=hid.led;
    outputWorker->post([output,enabled]{writeLED(*output,enabled);});
}
// Runs on the output worker.
bool writeRezero(RezeroOutput& output) {
    if(!output.connected.load()||!output.preparsed)return false;
    std::vector<char> report(output.length,0);report[0]=char(rezeroReport);
    if(HidP_SetUsageValue(HidP_Feature,rezeroPage,output.collection,rezeroUsage,0,output.preparsed,report.data(),ULONG(report.size()))!=HIDP_STATUS_SUCCESS)return false;
    return HidD_SetFeature(output.file,report.data(),ULONG(report.size()));
}

bool extendedKey(int key) {
    switch(key){
        case VK_INSERT:case VK_DELETE:case VK_HOME:case VK_END:case VK_PRIOR:case VK_NEXT:
        case VK_LEFT:case VK_RIGHT:case VK_UP:case VK_DOWN:case VK_NUMLOCK:case VK_DIVIDE:
        case VK_RCONTROL:case VK_RMENU:case VK_LWIN:case VK_RWIN:case VK_APPS:case VK_SNAPSHOT:return true;
        default:return false;
    }
}
INPUT keyInput(int key,bool down) {
    INPUT input{};input.type=INPUT_KEYBOARD;input.ki.wVk=WORD(key);
    input.ki.wScan=WORD(MapVirtualKeyW(UINT(key),MAPVK_VK_TO_VSC));
    input.ki.dwFlags=(down?0:KEYEVENTF_KEYUP)|(extendedKey(key)?KEYEVENTF_EXTENDEDKEY:0);
    return input;
}
// Injected presses per virtual key, on the key worker: a modifier held by its
// own button and by a shortcut is released only when neither holds it.
std::array<unsigned,256> injected{};
void postKey(int key,bool down,uint64_t modifiers){
    const std::pair<uint64_t,int> modifierKeys[]={{controlKey,VK_CONTROL},{altKey,VK_MENU},{shiftKey,VK_SHIFT},{windowsKey,VK_LWIN}};
    std::vector<INPUT> inputs;
    auto press=[&](int vk){if(!injected[vk]++)inputs.push_back(keyInput(vk,true));};
    auto release=[&](int vk){if(injected[vk]&&!--injected[vk])inputs.push_back(keyInput(vk,false));};
    if(down){for(auto [bit,vk]:modifierKeys)if(modifiers&bit)press(vk);press(key);}
    else{release(key);for(auto it=std::rbegin(modifierKeys);it!=std::rend(modifierKeys);++it)if(modifiers&it->first)release(it->second);}
    if(inputs.empty())return;
    SendInput(UINT(inputs.size()),inputs.data(),sizeof(INPUT));
}
void clearHeld(uint32_t device=0){heldKeys.release(device,postKey);}
void drainKeys(){
    bool overflowed=keyOverflow.exchange(false);
    if(overflowed)clearHeld();
    size_t r=keyRead.load(std::memory_order_relaxed);
    while(r!=keyWrite.load(std::memory_order_acquire)){
        KeyWork work=keyWork[r%keyWork.size()];keyRead.store(++r,std::memory_order_release);
        if(work.release){clearHeld(work.device);continue;}
        heldKeys.update(work.device,work.buttons,work.keys,work.modifiers,postKey);
    }
    if(keyOverflow.exchange(false)||overflowed)clearHeld();
}
void submitKeyWork(const KeyWork& work){
    size_t w=keyWrite.load(std::memory_order_relaxed);
    if(w-keyRead.load(std::memory_order_acquire)==keyWork.size()){keyOverflow=true;++overflows;}
    else{keyWork[w%keyWork.size()]=work;keyWrite.store(w+1,std::memory_order_release);}
    keyWorker->post(drainKeys);
}
void releaseKeys(uint32_t device=0){KeyWork work;work.release=true;work.device=device;submitKeyWork(work);}

// 2D outputs: wheel scroll, smooth scroll, zoom and keys for applications
// that do not use a compatibility framework (consi/axial 0.2.5). route()
// feeds each motion report's Outputs2D here; the state below lives on the
// loop thread and the input it produces is sent on the key worker, so held
// modifiers share its press counts with button shortcuts.
//
// The macOS service posts trackpad pan and pinch gestures. Windows cannot
// inject precision touchpad gestures, so they become what Windows itself
// delivers to most applications for them: pan is high-resolution (sub-notch)
// wheel input and pinch is Ctrl+wheel. Keyboard zoom presses Ctrl, not Cmd.
//
// Rates are per second and integrated over the measured report interval, so
// speed does not depend on the device's report rate; fractional remainders
// carry over between reports, so slow deflections still move. Values are
// post-gain axis units. Speeds are scaled to a full deflection (about 350 at
// gain 1): the macOS per-report tuning would scroll thousands of lines per
// second through Windows' wheel, so these differ from upstream.
constexpr double nominalReportSeconds=.008;          // interval assumed after a pause
constexpr uint64_t maxReportGapNs=50'000'000;        // a longer gap is a pause, not motion
constexpr double fullDeflection=350;                 // typical full-scale axis reading at gain 1
constexpr double wheelLinesPerSecond=30/fullDeflection;   // per axis unit: 10 notches/s at full deflection
constexpr double linesPerNotch=3;                    // Windows' default wheel scroll lines
constexpr double panPixelsPerSecond=1500/fullDeflection;  // per axis unit
constexpr double wheelUnitsPerPixel=WHEEL_DELTA/(linesPerNotch*20); // about 20 pixels per line
constexpr double zoomNotchesPerSecond=4/fullDeflection; // Ctrl+wheel notches per second per axis unit
constexpr double keyZoomStepsPerSecond=8/fullDeflection; // Ctrl+= / Ctrl+- presses per second per axis unit
constexpr float keyThreshold=16;                     // deflection that holds an arrow / starts key zoom
struct Remainder {
    double value=0;
    // Adds rate*seconds and returns the whole units ready to emit.
    int32_t take(double amount){value+=amount;double whole=std::trunc(value);value-=whole;return int32_t(whole);}
};
uint32_t output2DDevice=0;   // device whose motion currently drives 2D output
uint64_t last2DNs=0;
Remainder wheelX,wheelY,panX,panY,zoomWheel,keyZoomSteps;
bool keyZoomEngaged=false;
uint8_t arrowsHeld=0;        // bits: 0=Left 1=Right 2=Down 3=Up
// Bumped by stop2D: wheel and zoom input still queued on the key worker from
// before a focus, profile or device change is dropped, not sent to the new
// foreground application.
// The key worker holds output2DMutex from its generation check through the
// send, and stop2D bumps the generation under it, so once stop2D returns no
// earlier task can still inject.
std::atomic<uint64_t> output2DGeneration{0};
std::mutex output2DMutex;
bool current2D(uint64_t generation){return generation==output2DGeneration.load();}
// Key worker only.
void sendWheel(int32_t vertical,int32_t horizontal,bool control){
    std::vector<INPUT> inputs;
    auto wheel=[&](int32_t delta,DWORD flag){if(!delta)return;INPUT in{};in.type=INPUT_MOUSE;in.mi.dwFlags=flag;in.mi.mouseData=DWORD(delta);inputs.push_back(in);};
    bool press=control&&!injected[VK_CONTROL]++;
    if(press)inputs.push_back(keyInput(VK_CONTROL,true));
    wheel(vertical,MOUSEEVENTF_WHEEL);wheel(horizontal,MOUSEEVENTF_HWHEEL);
    if(control&&!--injected[VK_CONTROL])inputs.push_back(keyInput(VK_CONTROL,false));
    if(!inputs.empty())SendInput(UINT(inputs.size()),inputs.data(),sizeof(INPUT));
}
// The keys that type + and - in the foreground window's keyboard layout, like
// the macOS layout lookup: an unshifted +, else =, else Shift and +; an
// unshifted -, else Shift and -. Virtual keys are positions, so the US
// VK_OEM_PLUS is "=" there but another character on other layouts.
void pressZoomKey(bool in){
    HKL layout=GetKeyboardLayout(GetWindowThreadProcessId(GetForegroundWindow(),nullptr));
    auto scan=[&](wchar_t c)->SHORT{return VkKeyScanExW(c,layout);};
    auto plain=[](SHORT k){return k!=-1&&!(k&0xff00);};
    SHORT key=-1;
    if(in){key=scan(L'+');if(!plain(key)){SHORT equal=scan(L'=');if(plain(equal))key=equal;}}
    else key=scan(L'-');
    if(key==-1||(key&0xff00&~0x100))key=SHORT(in?VK_OEM_PLUS:VK_OEM_MINUS); // only Shift is acceptable
    uint64_t modifiers=controlKey|(key&0x100?shiftKey:0);
    postKey(key&0xff,true,modifiers);postKey(key&0xff,false,modifiers);
}
void setArrows(uint8_t want){
    uint8_t pressed=want&~arrowsHeld,released=arrowsHeld&~want;
    if(!pressed&&!released)return;
    arrowsHeld=want;
    keyWorker->post([pressed,released]{
        static constexpr int codes[4]{VK_LEFT,VK_RIGHT,VK_DOWN,VK_UP};
        for(int i=0;i<4;++i)if(released&(1u<<i))postKey(codes[i],false,0);
        for(int i=0;i<4;++i)if(pressed&(1u<<i))postKey(codes[i],true,0);
    });
}
// Ends every 2D output: held arrows are released and remainders dropped.
// Called on profile and focus changes, device removal, framework clients
// taking over and mock mode, so nothing is left stuck.
void stop2D(){
    {std::lock_guard lock(output2DMutex);++output2DGeneration;}
    setArrows(0);
    wheelX=wheelY=panX=panY=zoomWheel=keyZoomSteps={};keyZoomEngaged=false;
    last2DNs=0;output2DDevice=0;
}
void post2D(uint32_t device,const Outputs2D& v){
    namespace D=Destination;
    auto at=[&](int d){return v[size_t(d-D::first2D)];};
    uint64_t t=now();
    // One device drives 2D output at a time; another takes over only once the
    // current one has paused. An idle device does not take over; a moving one
    // starts from a clean state instead of the old owner's remainders and keys.
    if(output2DDevice!=device){
        if(yields2D(output2DDevice,device,last2DNs,t,maxReportGapNs))return;
        // An idle device still ends a paused owner's output, so nothing it
        // held (arrows above all) stays injected.
        if(std::all_of(v.begin(),v.end(),[](float x){return x==0;})){if(output2DDevice)stop2D();return;}
        if(output2DDevice)stop2D();
    }
    double seconds=output2DDevice==device&&last2DNs&&t>last2DNs&&t-last2DNs<=maxReportGapNs?double(t-last2DNs)*1e-9:nominalReportSeconds;
    output2DDevice=device;last2DNs=t;
    // Line scrolling in whole notches' worth of lines; smooth scrolling in
    // sub-notch wheel units. Pushing right scrolls right, pushing up scrolls up.
    auto lines=[&](Remainder& r,float x){if(x==0){r={};return 0;}return r.take(x*wheelLinesPerSecond*seconds);};
    auto pixels=[&](Remainder& r,float x){if(x==0){r={};return 0;}return r.take(x*panPixelsPerSecond*wheelUnitsPerPixel*seconds);};
    int32_t ly=lines(wheelY,at(D::scrollY)),lx=lines(wheelX,at(D::scrollX));
    int32_t vertical=int32_t(std::lround(ly*WHEEL_DELTA/linesPerNotch))+pixels(panY,at(D::panY));
    int32_t horizontal=int32_t(std::lround(lx*WHEEL_DELTA/linesPerNotch))+pixels(panX,at(D::panX));
    float zoom=at(D::zoom);
    int32_t zoomDelta=zoom==0?(zoomWheel={},0):zoomWheel.take(zoom*zoomNotchesPerSecond*WHEEL_DELTA*seconds);
    uint64_t generation=output2DGeneration.load();
    if(vertical||horizontal||zoomDelta)keyWorker->post([vertical,horizontal,zoomDelta,generation]{
        std::lock_guard lock(output2DMutex);
        if(!current2D(generation))return;
        if(vertical||horizontal)sendWheel(vertical,horizontal,false);
        if(zoomDelta)sendWheel(zoomDelta,0,true);
    });
    float ax=at(D::arrowsX),ay=at(D::arrowsY);uint8_t want=0;
    if(ax>keyThreshold)want|=0x02;else if(ax<-keyThreshold)want|=0x01;
    if(ay>keyThreshold)want|=0x08;else if(ay<-keyThreshold)want|=0x04;
    setArrows(want);
    // Keyboard zoom: the first press is immediate when the axis crosses
    // keyThreshold, later ones at a rate set by the deflection.
    float kz=at(D::keyZoom);
    if(std::abs(kz)<=keyThreshold){keyZoomSteps={};keyZoomEngaged=false;}
    else{
        if(!keyZoomEngaged){keyZoomEngaged=true;keyZoomSteps.value=1;}
        if(int32_t n=keyZoomSteps.take(std::abs(kz)*keyZoomStepsPerSecond*seconds);n>0)
            keyWorker->post([n,in=kz>0,generation]{for(int32_t i=0;i<n;++i){std::lock_guard lock(output2DMutex);if(!current2D(generation))return;pressZoomKey(in);}});
    }
}

void closePeer(Peer& p) {
    if(p.fd==INVALID_SOCKET)return;
    loop.remove(p.event);WSACloseEvent(p.event);closesocket(p.fd);
    p.fd=INVALID_SOCKET;p.event=nullptr;p.queue.clear();p.writeOffset=0;p.readOffset=0;
}
void flush(Peer& p) {
    while(p.fd!=INVALID_SOCKET&&!p.queue.empty()) {
        const char* bytes=reinterpret_cast<const char*>(&p.queue.front());
        int n=send(p.fd,bytes+p.writeOffset,int(sizeof(Event)-p.writeOffset),0);
        if(n<0&&socketError()==WSAEWOULDBLOCK)break; // FD_WRITE resumes the queue.
        if(n<0&&socketError()==WSAEINTR)continue;
        if(n<=0){closePeer(p);return;}
        p.writeOffset+=size_t(n);
        if(p.writeOffset==sizeof(Event)){p.queue.pop();p.writeOffset=0;}
    }
}
void enqueue(Peer& p,const Event& e) {
    // Never replace a partly written front frame: a 64-byte short write is
    // exceptionally rare. Disconnect rather than corrupt an ABI frame.
    if(p.writeOffset&&p.queue.size()==1){++overflows;closePeer(p);return;}
    if(!p.queue.push(e)){++overflows;closePeer(p);return;}
    flush(p);
}
// Zero calibration: the deflection captured by the "calibrate" request becomes
// the device's rest position, until it is cleared or the device is removed.
std::map<uint32_t,std::array<int16_t,6>> zeroOffsets;
std::map<uint32_t,Event> lastMotion;
void sendCommand(const Event& raw,uint32_t flags){
    Event command=raw;command.kind=Kind::command;command.flags=flags;
    if(webServer)webServer->receive(command);
    for(auto& p:peers)if(p.fd!=INVALID_SOCKET&&p.registered&&!p.injecting&&!p.observe&&(mockMode||p.foreground))enqueue(p,command);
}
// Brings the settings window forward: a running app waits on this event (and
// lets any process take the foreground for it); otherwise start the app.
void showSettings(){
    if(HANDLE event=OpenEventW(EVENT_MODIFY_STATE,FALSE,L"Local\\Axial.ShowSettings")){SetEvent(event);CloseHandle(event);return;}
    std::wstring path(MAX_PATH,L'\0');DWORD n;
    while((n=GetModuleFileNameW(nullptr,path.data(),DWORD(path.size())))==path.size())path.resize(path.size()*2);
    path.resize(n);path=path.substr(0,path.find_last_of(L"\\/")+1)+L"Axial.exe";
    if(GetFileAttributesW(path.c_str())==INVALID_FILE_ATTRIBUTES)return;
    std::wstring command=L"\""+path+L"\"";STARTUPINFOW startup{};startup.cb=sizeof(startup);PROCESS_INFORMATION process{};
    if(CreateProcessW(path.c_str(),command.data(),nullptr,nullptr,FALSE,0,nullptr,nullptr,&startup,&process)){CloseHandle(process.hThread);CloseHandle(process.hProcess);}
}
void route(const Event& input) {
    ++reports;
    Event raw=input;
    if(raw.kind==Kind::removed){zeroOffsets.erase(raw.device);lastMotion.erase(raw.device);}
    else if(auto zero=zeroOffsets.find(raw.device);zero!=zeroOffsets.end())
        for(size_t i=0;i<6;++i)raw.axes[i]=int16_t(std::clamp(int(input.axes[i])-int(zero->second[i]),-32768,32767));
    if(input.kind==Kind::motion)lastMotion[input.device]=input;
    Profile* selected=&activeProfile;
    uint32_t suppressed=0;
    uint32_t ignoredPrevious=0;uint32_t* previous=&ignoredPrevious;
    if(mockMode)for(size_t i=0;i<virtualDevices.size();++i)if(virtualDevices[i].device==raw.device){previous=&virtualButtonState[i];break;}
    for(auto& h:hidDevices)if(h.active()&&h.decoder.state.device==raw.device){selected=&h.profile;previous=&h.previousButtons;if(raw.kind==Kind::buttons)h.suppressedButtons&=raw.buttons;suppressed=h.suppressedButtons;break;}
    if(raw.kind==Kind::buttons){
        uint32_t pressed=raw.buttons&~*previous;*previous=raw.buttons;
        for(int i=0;i<32;++i)if(pressed&(1u<<i))switch(selected->actions[i]){
            case Action::dominant:selected->motion.dominant=!selected->motion.dominant;break;
            case Action::translation:selected->motion.translation=!selected->motion.translation;break;
            case Action::rotation:selected->motion.rotation=!selected->motion.rotation;break;
            case Action::faster:for(auto& gain:selected->motion.gain)gain=std::min(20.f,gain*1.25f);break;
            case Action::slower:for(auto& gain:selected->motion.gain)gain=std::max(.01f,gain/1.25f);break;
            case Action::fit:sendCommand(raw,commandFit);break;
            case Action::settings:if(!mockMode)outputWorker->post(showSettings);break;
            case Action::none:break;
            default:sendCommand(raw,viewCommand(View(int(selected->actions[i])-int(Action::front)+int(View::front))));break;
        }
    }
    Outputs2D out2d{};
    Event e=filter(raw,selected->motion,&out2d);
    e.buttons&=~suppressed;
    if(webServer)webServer->receive(e);
    for(auto& p:peers)if(p.fd!=INVALID_SOCKET&&p.registered&&!p.injecting){
        if(p.observe)enqueue(p,raw);
        else if(mockMode||p.foreground||raw.kind==Kind::added||raw.kind==Kind::removed||raw.kind==Kind::reset)enqueue(p,e);
    }
    // 2D output follows the device driving it. Other devices' reports do not
    // interrupt it; removal, focus resets and loss of eligibility end it.
    if(raw.kind==Kind::motion){
        bool wants2D=std::any_of(selected->motion.axisMap.begin(),selected->motion.axisMap.end(),[](int d){return d>=Destination::first2D;});
        auto frameworkClient=[]{ // a framework client owns the input when it is in front
            for(auto& p:peers)if(p.fd!=INVALID_SOCKET&&p.registered&&!p.observe&&!p.injecting&&p.foreground)return true;
            return false;
        };
        if(wants2D&&!mockMode&&!frameworkClient())post2D(raw.device,out2d);
        else if(output2DDevice==raw.device)stop2D();
    }
    else if((raw.kind==Kind::removed&&output2DDevice==raw.device)||raw.kind==Kind::reset)stop2D();
    if(raw.kind==Kind::buttons&&!mockMode){
        KeyWork work;work.device=raw.device;work.buttons=e.buttons;work.keys=selected->keys;work.modifiers=selected->modifiers;submitKeyWork(work);
    }
    if(raw.kind==Kind::removed||raw.kind==Kind::reset)releaseKeys(raw.device);
}
void resetFocus(){for(auto& h:hidDevices)if(h.active())h.suppressedButtons=h.decoder.state.buttons;Event e;e.kind=Kind::reset;e.received=now();route(e);}
void selectProfile() {
    activeProfile=Profile{};
    stop2D(); // the new profile may route differently: release held keys
    if(!configuration)return;
    auto it=configuration->profiles.find(foregroundApp);
    if(it==configuration->profiles.end())it=configuration->profiles.find("*");
    if(it!=configuration->profiles.end())activeProfile=it->second;
    for(auto& h:hidDevices)if(h.active()){
        h.profile=activeProfile;
        char suffix[16];snprintf(suffix,sizeof(suffix),"@%04x:%04x",h.decoder.state.vendor,h.decoder.state.product);
        auto device=configuration->profiles.find(foregroundApp+suffix);
        if(device==configuration->profiles.end())device=configuration->profiles.find(std::string("*")+suffix);
        if(device!=configuration->profiles.end())h.profile=device->second;
        setLED(h,h.profile.led);
    }
}

std::atomic<bool> stopping{false};
// Hardware zero calibration, timed like 3DxWare: the LED blinks for about four
// seconds and the device is rezeroed halfway through, once the cap has settled.
// A device that rejects the request is calibrated in software instead.
void finishCalibration(uint32_t id,bool rezeroed) {
    for(auto& h:hidDevices)if(h.active()&&h.decoder.state.device==id){
        if(rezeroed){zeroOffsets.erase(id);h.deviceCalibrated=true;}
        else if(auto motion=lastMotion.find(id);motion!=lastMotion.end()){
            zeroOffsets[id]=motion->second.axes;Event e=motion->second;e.received=now();route(e);
        }
        return;
    }
}
void restoreLED(uint32_t id){for(auto& h:hidDevices)if(h.active()&&h.decoder.state.device==id){h.requestedLED=-1;setLED(h,h.profile.led);}}
void calibrateDevice(HID& h) {
    auto rezero=h.rezero;auto led=h.led;uint32_t id=h.decoder.state.device;
    if(rezero->busy.exchange(true))return;
    std::thread([rezero,led,id]{
        bool on=false;
        auto blink=[&](int toggles){
            for(int i=0;i<toggles&&rezero->connected&&!stopping;++i){
                on=!on;if(led)outputWorker->post([led,on]{writeLED(*led,on);});Sleep(265);
            }
        };
        blink(8);
        auto result=std::make_shared<std::promise<bool>>();auto rezeroed=result->get_future();
        outputWorker->post([rezero,result]{result->set_value(!stopping&&writeRezero(*rezero));});
        bool ok=rezeroed.get();
        loop.post([id,ok]{finishCalibration(id,ok);});
        blink(8);
        rezero->busy=false;
        if(!stopping)loop.post([id]{restoreLED(id);});
    }).detach();
}

// ---- HID input ---------------------------------------------------------
void readNext(HID& h);
void removeDevice(HID& h) {
    if(!h.active())return;
    CancelIoEx(h.file,&h.overlapped);DWORD ignored=0;GetOverlappedResult(h.file,&h.overlapped,&ignored,TRUE);
    loop.remove(h.overlapped.hEvent);
    Event e=h.decoder.state;e.axes={};e.buttons=0;e.kind=Kind::removed;e.received=now();route(e);
    if(h.led)h.led->connected=false;
    if(h.rezero)h.rezero->connected=false;
    h.led.reset();h.rezero.reset();CloseHandle(h.overlapped.hEvent);CloseHandle(h.file);h.file=INVALID_HANDLE_VALUE;h.path.clear();
}
// Windows pads every input report to the longest report of the collection.
// Restore each report's own length, as delivered by IOKit on macOS.
size_t reportLength(const HID& h,size_t length) {
    if(!length)return 0;
    switch(h.buffer[0]){
        case 1:return std::min(length,size_t(h.sixAxisReport?13:7));
        case 2:return std::min(length,size_t(7));
        case 3:return std::min(length,size_t(5));
        case 0x1c:case 0x1d:return std::min(length,size_t(13));
        case 0x17:return std::min(length,size_t(3)); // battery level; padded by Windows
        default:return length;
    }
}
void completed(HID& h) {
    DWORD length=0;
    if(!GetOverlappedResult(h.file,&h.overlapped,&length,FALSE)){
        DWORD error=GetLastError();if(error==ERROR_IO_INCOMPLETE)return;
        removeDevice(h);return;
    }
    uint64_t begin=now();Event e;
    std::span<const uint8_t> report(h.buffer.data(),reportLength(h,length));
    if(h.decoder.decode(report,begin,e)){e.decoded=now();route(e);}else if(!batteryReport(report))++rejected;
    if(h.active())readNext(h);
}
void readNext(HID& h) {
    for(;;){
        ResetEvent(h.overlapped.hEvent);
        if(ReadFile(h.file,h.buffer.data(),DWORD(h.buffer.size()),nullptr,&h.overlapped)){
            // Completed synchronously: the event is set, the loop picks it up.
            return;
        }
        DWORD error=GetLastError();
        if(error==ERROR_IO_PENDING)return;
        removeDevice(h);return;
    }
}
std::vector<std::wstring> hidPaths() {
    std::vector<std::wstring> paths;GUID guid;HidD_GetHidGuid(&guid);
    HDEVINFO info=SetupDiGetClassDevsW(&guid,nullptr,nullptr,DIGCF_PRESENT|DIGCF_DEVICEINTERFACE);
    if(info==INVALID_HANDLE_VALUE)return paths;
    SP_DEVICE_INTERFACE_DATA data{};data.cbSize=sizeof(data);
    for(DWORD i=0;SetupDiEnumDeviceInterfaces(info,nullptr,&guid,i,&data);++i){
        DWORD size=0;SetupDiGetDeviceInterfaceDetailW(info,&data,nullptr,0,&size,nullptr);
        if(!size)continue;
        std::vector<char> storage(size);auto detail=reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage.data());
        detail->cbSize=sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if(SetupDiGetDeviceInterfaceDetailW(info,&data,detail,size,nullptr,nullptr))paths.emplace_back(detail->DevicePath);
    }
    SetupDiDestroyDeviceInfoList(info);return paths;
}
void openDevice(const std::wstring& path) {
    HANDLE file=CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_FLAG_OVERLAPPED,nullptr);
    if(file==INVALID_HANDLE_VALUE)file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_FLAG_OVERLAPPED,nullptr);
    if(file==INVALID_HANDLE_VALUE)return;
    HIDD_ATTRIBUTES attributes{};attributes.Size=sizeof(attributes);
    PHIDP_PREPARSED_DATA preparsed=nullptr;HIDP_CAPS caps{};
    bool ok=HidD_GetAttributes(file,&attributes)&&deviceSpec(attributes.VendorID,attributes.ProductID)&&
        HidD_GetPreparsedData(file,&preparsed)&&HidP_GetCaps(preparsed,&caps)==HIDP_STATUS_SUCCESS&&
        caps.UsagePage==1&&caps.Usage==8&&caps.InputReportByteLength>=7;
    if(!ok||loop.capacity()==0){if(preparsed)HidD_FreePreparsedData(preparsed);CloseHandle(file);return;}
    for(auto& h:hidDevices)if(!h.active()){
        h=HID{};h.file=file;h.path=path;h.buffer.assign(caps.InputReportByteLength,0);
        h.overlapped.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        // Report 1 carries all six axes when it contains Rx (usage 0x33).
        std::vector<HIDP_VALUE_CAPS> values(caps.NumberInputValueCaps);USHORT count=caps.NumberInputValueCaps;
        if(count&&HidP_GetValueCaps(HidP_Input,values.data(),&count,preparsed)==HIDP_STATUS_SUCCESS)
            for(USHORT i=0;i<count;++i){const auto& v=values[i];
                USAGE low=v.IsRange?v.Range.UsageMin:v.NotRange.Usage,high=v.IsRange?v.Range.UsageMax:v.NotRange.Usage;
                if(v.ReportID==1&&v.UsagePage==1&&low<=0x33&&high>=0x33)h.sixAxisReport=true;
            }
        // LED: generic indicator usage (page 8, usage 0x4b) in an output report.
        std::vector<HIDP_BUTTON_CAPS> buttons(caps.NumberOutputButtonCaps);count=caps.NumberOutputButtonCaps;
        bool keepPreparsed=false;
        if(count&&HidP_GetButtonCaps(HidP_Output,buttons.data(),&count,preparsed)==HIDP_STATUS_SUCCESS)
            for(USHORT i=0;i<count;++i){const auto& b=buttons[i];
                USAGE low=b.IsRange?b.Range.UsageMin:b.NotRange.Usage,high=b.IsRange?b.Range.UsageMax:b.NotRange.Usage;
                if(b.UsagePage==8&&low<=0x4b&&high>=0x4b){h.led=std::make_shared<LEDOutput>(file,preparsed,b.ReportID,b.LinkCollection,caps.OutputReportByteLength);keepPreparsed=true;break;}
            }
        // Hardware rezero: the vendor feature report 3DxWare uses for calibration.
        std::vector<HIDP_VALUE_CAPS> features(caps.NumberFeatureValueCaps);count=caps.NumberFeatureValueCaps;
        if(count&&HidP_GetValueCaps(HidP_Feature,features.data(),&count,preparsed)==HIDP_STATUS_SUCCESS)
            for(USHORT i=0;i<count;++i){const auto& v=features[i];
                USAGE low=v.IsRange?v.Range.UsageMin:v.NotRange.Usage,high=v.IsRange?v.Range.UsageMax:v.NotRange.Usage;
                if(v.ReportID==rezeroReport&&v.UsagePage==rezeroPage&&low<=rezeroUsage&&high>=rezeroUsage){
                    auto rezero=std::make_shared<RezeroOutput>(file,v.LinkCollection,caps.FeatureReportByteLength);
                    if(rezero->preparsed)h.rezero=rezero;
                    break;
                }
            }
        if(!keepPreparsed)HidD_FreePreparsedData(preparsed);
        auto& e=h.decoder.state;e.device=nextDevice++;e.vendor=attributes.VendorID;e.product=attributes.ProductID;
        HID* self=&h;loop.add(h.overlapped.hEvent,[self]{completed(*self);});
        selectProfile();
        Event connected=e;connected.kind=Kind::added;connected.received=now();route(connected);
        readNext(h);return;
    }
    HidD_FreePreparsedData(preparsed);CloseHandle(file);
}
void scanDevices() {
    if(mockMode)return;
    auto paths=hidPaths();
    for(auto& h:hidDevices)if(h.active()&&std::find(paths.begin(),paths.end(),h.path)==paths.end())removeDevice(h);
    for(const auto& path:paths){
        bool known=std::any_of(hidDevices.begin(),hidDevices.end(),[&](const HID& h){return h.active()&&h.path==path;});
        if(!known)openDevice(path);
    }
}

// ---- Event socket ------------------------------------------------------
std::string userSID(){HANDLE self=GetCurrentProcess();return sn::processUser(self);}
bool secureDirectory(const std::string& directory) {
    // Owner-only access for the socket directory created by the service.
    std::wstring path=wide(directory);
    if(GetFileAttributesW(path.c_str())==INVALID_FILE_ATTRIBUTES){
        std::wstring sddl=L"D:P(A;OICI;FA;;;"+wide(serviceUser)+L")(A;OICI;FA;;;SY)";
        PSECURITY_DESCRIPTOR descriptor=nullptr;
        if(!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(),SDDL_REVISION_1,&descriptor,nullptr))return false;
        SECURITY_ATTRIBUTES attributes{sizeof(attributes),descriptor,FALSE};
        std::error_code ignored;std::filesystem::create_directories(std::filesystem::path(path).parent_path(),ignored);
        bool created=CreateDirectoryW(path.c_str(),&attributes)||GetLastError()==ERROR_ALREADY_EXISTS;
        LocalFree(descriptor);if(!created)return false;
    }
    DWORD attributes=GetFileAttributesW(path.c_str());
    return attributes!=INVALID_FILE_ATTRIBUTES&&(attributes&FILE_ATTRIBUTE_DIRECTORY)&&!(attributes&FILE_ATTRIBUTE_REPARSE_POINT);
}
Socket listener(bool control) {
    auto path=socketPath(control);
    Socket fd=socket(AF_UNIX,SOCK_STREAM,0);if(fd==INVALID_SOCKET)return fd;socketOptions(fd);
    sockaddr_un a{};a.sun_family=AF_UNIX;
    if(path.size()>=sizeof(a.sun_path)){closesocket(fd);return INVALID_SOCKET;}
    memcpy(a.sun_path,path.c_str(),path.size()+1);DeleteFileW(wide(path).c_str());
    if(bind(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a))||listen(fd,32)){closesocket(fd);return INVALID_SOCKET;}
    return fd;
}
void readPeer(Peer& p) {
    while(p.fd!=INVALID_SOCKET) {
        int n=recv(p.fd,reinterpret_cast<char*>(&p.incoming)+p.readOffset,int(sizeof(Event)-p.readOffset),0);
        if(n<0&&socketError()==WSAEWOULDBLOCK)return;
        if(n<0&&socketError()==WSAEINTR)continue;
        if(n<=0){closePeer(p);return;}
        p.readOffset+=size_t(n);if(p.readOffset<sizeof(Event))continue;p.readOffset=0;
        Event e=p.incoming;
        if(!valid(e)){closePeer(p);return;}
        if(!p.registered) {
            if(e.kind!=Kind::hello){closePeer(p);return;}
            p.registered=true;p.observe=e.flags&Flags::monitor;p.injecting=e.flags&Flags::replay;
            if(p.injecting&&!mockMode){closePeer(p);return;}
            if(!p.injecting){
                for(const auto& h:hidDevices)if(h.active()){Event a=h.decoder.state;a.kind=Kind::added;enqueue(p,a);if(p.fd==INVALID_SOCKET)return;}
                for(const auto& a:virtualDevices)if(a.device){Event b=a;b.kind=Kind::added;enqueue(p,b);if(p.fd==INVALID_SOCKET)return;}
            }
        } else if(p.injecting) {
            if(e.kind==Kind::hello){closePeer(p);return;}
            if(e.device){
                auto v=std::find_if(virtualDevices.begin(),virtualDevices.end(),[&](const auto& item){return item.device==e.device;});
                if(v==virtualDevices.end()&&e.kind!=Kind::removed)v=std::find_if(virtualDevices.begin(),virtualDevices.end(),[](const auto& item){return !item.device;});
                if(v!=virtualDevices.end()){
                    if(!v->device||e.kind==Kind::added||e.kind==Kind::removed)virtualButtonState[size_t(v-virtualDevices.begin())]=0;
                    *v=e.kind==Kind::removed?Event{}:e;
                }
            }
            e.decoded=now(); // Marks service entry for optional benchmark diagnostics.
            route(e);
        } else {closePeer(p);return;}
    }
}
void peerReady(Peer& p) {
    WSANETWORKEVENTS events{};
    if(WSAEnumNetworkEvents(p.fd,p.event,&events)!=0){closePeer(p);return;}
    if(events.lNetworkEvents&(FD_READ|FD_CLOSE))readPeer(p);
    if(p.fd!=INVALID_SOCKET&&(events.lNetworkEvents&FD_WRITE))flush(p);
    if(p.fd!=INVALID_SOCKET&&(events.lNetworkEvents&FD_CLOSE))closePeer(p);
}
bool sameUser(DWORD pid,sn::ProcessIdentity& identity){identity=sn::processIdentity(pid);return identity.pid&&identity.user==serviceUser;}
void acceptEvents(Socket listenerFD,HANDLE listenerEvent) {
    WSANETWORKEVENTS events{};WSAEnumNetworkEvents(listenerFD,listenerEvent,&events);
    for(;;){
        Socket fd=accept(listenerFD,nullptr,nullptr);if(fd==INVALID_SOCKET)return;socketOptions(fd);
        DWORD pid=peerProcess(fd);sn::ProcessIdentity identity;
        if(!pid||!sameUser(pid,identity)||!loop.capacity()){closesocket(fd);continue;}
        auto slot=std::find_if(peers.begin(),peers.end(),[](const Peer& p){return p.fd==INVALID_SOCKET;});
        if(slot==peers.end()){closesocket(fd);continue;}
        Peer& p=*slot;p=Peer{};p.fd=fd;p.pid=pid;p.identity=identity;resolveForeground(p);
        int buffer=4096;setsockopt(fd,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<char*>(&buffer),sizeof(buffer));
        p.event=WSACreateEvent();WSAEventSelect(fd,p.event,FD_READ|FD_WRITE|FD_CLOSE);
        Peer* ptr=&p;loop.add(p.event,[ptr]{peerReady(*ptr);});
    }
}

// ---- Configuration -----------------------------------------------------
bool number(const json::value* x){return x&&x->is_number()&&std::isfinite(x->to_number<double>());}
std::unique_ptr<Configuration> parseConfig(const json::value& value) {
    auto d=value.if_object();if(!d)return nullptr;
    auto version=d->if_contains("version");auto profiles=d->if_contains("profiles");
    if(!number(version)||version->to_number<double>()!=1||!profiles||!profiles->is_object())return nullptr;
    if(profiles->as_object().size()>128)return nullptr;
    auto c=std::make_unique<Configuration>();
    c->web.enabled=!mockMode;
    auto webDirectory=mockMode?std::filesystem::path(wide(settingsPath)).parent_path()/L"web":std::filesystem::path(wide(dataDirectory()))/L"Web";
    c->web.certificate=utf8((webDirectory/L"server.crt").wstring());c->web.key=utf8((webDirectory/L"server.key").wstring());
    if(auto web=d->if_contains("web")){
        if(!web->is_object())return nullptr;auto enabled=web->as_object().if_contains("enabled");
        if(enabled&&!enabled->is_bool())return nullptr;if(enabled)c->web.enabled=enabled->as_bool();
    }
    for(const auto& [key,item]:profiles->as_object()){
        if(key.empty()||key.size()>255||!item.is_object())return nullptr;
        const auto& v=item.as_object();Profile p;
        for(const char* field:{"gain","deadzone","invert"}){
            auto a=v.if_contains(field);if(!a)continue;
            if(!a->is_array()||a->as_array().size()!=6)return nullptr;
            for(int i=0;i<6;++i){const auto& x=a->as_array()[i];
                if(std::string(field)=="invert"){if(!x.is_bool())return nullptr;p.motion.invert[i]=x.as_bool();continue;}
                if(!number(&x))return nullptr;double n=x.to_number<double>();
                if(std::string(field)=="gain"){if(n<0||n>20)return nullptr;p.motion.gain[i]=float(n);}
                else{if(n<0||n>1000)return nullptr;p.motion.deadzone[i]=float(n);}
            }
        }
        if(auto a=v.if_contains("axisMap")){
            if(!a->is_array()||a->as_array().size()!=6)return nullptr;
            std::array<bool,Destination::last+1> seen{};
            for(int i=0;i<6;++i){const auto& x=a->as_array()[i];
                if(!number(&x))return nullptr;double n=x.to_number<double>();
                if(n<Destination::none||n>Destination::last||std::floor(n)!=n)return nullptr;
                int d=int(n); // destination of physical axis i; any number may be none
                if(d>=0){if(seen[size_t(d)])return nullptr;seen[size_t(d)]=true;}
                p.motion.axisMap[i]=d;
            }
        }
        for(const char* field:{"dominant","translation","rotation","orbit","led"})if(auto x=v.if_contains(field);x&&!x->is_bool())return nullptr;
        auto flag=[&](const char* field,bool fallback){auto x=v.if_contains(field);return x?x->as_bool():fallback;};
        p.motion.dominant=flag("dominant",false);p.motion.translation=flag("translation",true);
        p.motion.rotation=flag("rotation",true);p.motion.orbit=flag("orbit",true);p.led=flag("led",true);
        std::array<std::string,32> commands{};
        if(auto buttons=v.if_contains("buttons")){
            if(!buttons->is_array()||buttons->as_array().size()>32)return nullptr;
            const auto& list=buttons->as_array();
            for(size_t i=0;i<list.size();++i){
                if(!list[i].is_object())return nullptr;const auto& b=list[i].as_object();
                auto keyCode=b.if_contains("keyCode"),modifiers=b.if_contains("modifiers"),command=b.if_contains("command"),label=b.if_contains("label"),action=b.if_contains("action");
                if(keyCode){if(!number(keyCode))return nullptr;double key=keyCode->to_number<double>();if(key<1||key>254||std::floor(key)!=key)return nullptr;p.keys[i]=int(key);}
                if(modifiers){if(!number(modifiers))return nullptr;double flags=modifiers->to_number<double>();if(flags<0||flags>0xffffffff||std::floor(flags)!=flags)return nullptr;p.modifiers[i]=uint64_t(flags);}
                if(command&&(!command->is_string()||command->as_string().size()>4096||keyCode))return nullptr;
                if(label&&(!label->is_string()||label->as_string().size()>128))return nullptr;
                if(action){
                    if(!action->is_string()||keyCode||command)return nullptr;
                    auto key=std::find_if(std::begin(keyActions),std::end(keyActions),[&](const auto& k){return action->as_string()==k.first;});
                    auto found=std::find_if(std::begin(actionNames),std::end(actionNames),[&](const char* a){return action->as_string()==a;});
                    if(key!=std::end(keyActions)){p.keys[i]=key->second;p.modifiers[i]=0;}
                    else if(found!=std::end(actionNames))p.actions[i]=Action(found-std::begin(actionNames));
                    else return nullptr;
                }
                if(command)commands[i]=std::string(command->as_string());
            }
        }
        c->web.commands.emplace(std::string(key),std::move(commands));
        c->profiles.emplace(std::string(key),p);
    }
    return c;
}
bool writeSettings(const json::value& value,std::string& error) {
    auto path=std::filesystem::path(wide(settingsPath));std::error_code ec;
    std::filesystem::create_directories(path.parent_path(),ec);
    auto temporary=path;temporary+=L".tmp";
    {std::ofstream file(temporary,std::ios::binary|std::ios::trunc);
        file<<json::serialize(value);file.flush();if(!file){error="Could not save settings";return false;}}
    if(!MoveFileExW(temporary.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)){error="Could not save settings";DeleteFileW(temporary.c_str());return false;}
    return true;
}

struct Snapshot {
    std::array<Event,16> latest{};
    size_t count=0,clients=0;
    uint64_t reports=0,overflows=0,rejected=0;
    DWORD foreground=0;std::string app;
    std::array<bool,16> ledSupported{};
    std::array<int,16> ledState{};
    std::array<uint32_t,16> ledError{};
    std::array<bool,16> calibrated{},rezero{},calibrating{},deviceCalibrated{};
};
json::object status() {
    Snapshot s=loop.sync([]{
        Snapshot snapshot;
        for(const auto& h:hidDevices)if(h.active()&&snapshot.count<16){size_t i=snapshot.count++;snapshot.latest[i]=h.decoder.state;snapshot.ledSupported[i]=bool(h.led);snapshot.ledState[i]=h.led?h.led->state.load():-1;snapshot.ledError[i]=h.led?h.led->error.load():0;
            snapshot.rezero[i]=bool(h.rezero);snapshot.calibrating[i]=h.rezero&&h.rezero->busy.load();snapshot.deviceCalibrated[i]=h.deviceCalibrated;}
        for(const auto& e:virtualDevices)if(e.device&&snapshot.count<16)snapshot.latest[snapshot.count++]=e;
        // Report axes as clients see them, relative to a calibrated rest position.
        for(size_t i=0;i<snapshot.count;++i)if(auto zero=zeroOffsets.find(snapshot.latest[i].device);zero!=zeroOffsets.end()){
            snapshot.calibrated[i]=true;auto& axes=snapshot.latest[i].axes;
            for(size_t a=0;a<6;++a)axes[a]=int16_t(std::clamp(int(axes[a])-int(zero->second[a]),-32768,32767));
        }
        for(const auto& p:peers)if(p.fd!=INVALID_SOCKET&&p.registered)++snapshot.clients;
        snapshot.reports=reports;snapshot.overflows=overflows;snapshot.rejected=rejected;snapshot.foreground=foregroundPID;snapshot.app=foregroundApp;
        return snapshot;
    });
    json::array items;
    for(size_t i=0;i<s.count;++i){const auto& e=s.latest[i];auto spec=deviceSpec(e.vendor,e.product);
        json::array axes;for(int16_t x:e.axes)axes.push_back(x);
        items.push_back(json::object{{"id",e.device},{"vendor",e.vendor},{"product",e.product},{"name",spec?spec->name:"Unknown"},
            {"buttonCount",spec?spec->buttons.size():0},{"axes",axes},{"buttons",e.buttons},{"ledSupported",s.ledSupported[i]},
            {"ledState",s.ledState[i]},{"ledError",s.ledError[i]},{"calibrated",s.calibrated[i]},
            {"rezero",s.rezero[i]},{"calibrating",s.calibrating[i]},{"deviceCalibrated",s.deviceCalibrated[i]}});
    }
    PROCESS_MEMORY_COUNTERS memory{};GetProcessMemoryInfo(GetCurrentProcess(),&memory,sizeof(memory));
    FILETIME created,exited,kernel,user;GetProcessTimes(GetCurrentProcess(),&created,&exited,&kernel,&user);
    auto ticks=[](FILETIME t){return double((uint64_t(t.dwHighDateTime)<<32)|t.dwLowDateTime)/1e7;};
    boost::system::error_code ec;auto web=json::parse(webServer->status(),ec);
    return json::object{{"version",1},{"mock",mockMode},{"devices",items},{"clients",s.clients},{"reports",s.reports},
        {"overflows",s.overflows},{"rejected",s.rejected},{"foregroundPID",s.foreground},{"foregroundApp",s.app},
        // Windows has no Accessibility permission for SendInput; shortcuts cannot
        // reach applications running elevated unless Axial runs elevated too.
        {"accessibility",true},{"elevated",[]{HANDLE token;TOKEN_ELEVATION e{};DWORD n=0;bool r=false;
            if(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token)){if(GetTokenInformation(token,TokenElevation,&e,sizeof(e),&n))r=e.TokenIsElevated;CloseHandle(token);}return r;}()},
        {"residentBytes",uint64_t(memory.WorkingSetSize)},{"cpuSeconds",ticks(kernel)+ticks(user)},{"web",ec?json::value(json::object{}):web}};
}
std::atomic<bool> stopRequested{false};
json::value handle(const json::value& request) {
    auto object=request.if_object();if(!object)return json::object{{"error","Expected a JSON object"}};
    auto opValue=object->if_contains("op");std::string op=opValue&&opValue->is_string()?std::string(opValue->as_string()):"";
    if(op=="status")return status();
    if(op=="retryWeb"){webServer->retry();return json::object{{"ok",true}};}
    if(op=="requestAccessibility")return json::object{{"trusted",true}};
    if(op=="stop"){stopRequested=true;return json::object{{"ok",true}};}
    if(op=="calibrate"){
        auto clearValue=object->if_contains("clear"),deviceValue=object->if_contains("device");
        if(clearValue&&!clearValue->is_bool())return json::object{{"error","clear must be a boolean"}};
        if(deviceValue&&!(deviceValue->is_int64()&&deviceValue->as_int64()>0&&deviceValue->as_int64()<=UINT32_MAX))return json::object{{"error","device must be a device id"}};
        bool clear=clearValue&&clearValue->as_bool();uint32_t device=deviceValue?uint32_t(deviceValue->as_int64()):0;
        auto [changed,hardware]=loop.sync([clear,device]{
            size_t count=0,hardware=0;
            // Devices that support it rezero themselves; the result arrives later.
            std::vector<uint32_t> rezeroed;
            if(!clear)for(auto& h:hidDevices)if(h.active()&&h.rezero&&(!device||h.decoder.state.device==device)){
                calibrateDevice(h);rezeroed.push_back(h.decoder.state.device);++count;++hardware;
            }
            // Re-send each device's last reading so clients see the new rest position at once.
            for(auto [id,motion]:lastMotion){
                if((device&&id!=device)||std::find(rezeroed.begin(),rezeroed.end(),id)!=rezeroed.end())continue;
                if(clear){if(!zeroOffsets.erase(id))continue;}else zeroOffsets[id]=motion.axes;
                ++count;motion.received=now();route(motion);
            }
            if(clear)for(auto it=zeroOffsets.begin();it!=zeroOffsets.end();){
                if(!device||it->first==device){it=zeroOffsets.erase(it);++count;}else ++it;
            }
            return std::pair{count,hardware};
        });
        return json::object{{"ok",true},{"calibrated",changed},{"hardware",hardware}};
    }
    if(op=="getConfig"){std::lock_guard lock(documentMutex);return document;}
    if(op=="getCommands"){std::lock_guard lock(documentMutex);return commandCatalog;}
    if(op=="commands"){
        auto app=object->if_contains("app");auto commands=object->if_contains("commands");
        if(!app||!app->is_string()||app->as_string().empty()||app->as_string().size()>255||!commands||!commands->is_array()||commands->as_array().size()>4096)return json::object{{"error","Invalid commands"}};
        for(const auto& command:commands->as_array()){
            auto c=command.if_object();if(!c)return json::object{{"error","Invalid command"}};
            auto id=c->if_contains("id"),label=c->if_contains("label");
            if(!id||!id->is_string()||id->as_string().empty()||id->as_string().size()>4096||!label||!label->is_string()||label->as_string().size()>4096)return json::object{{"error","Invalid command"}};
        }
        std::lock_guard lock(documentMutex);
        if(!commandCatalog.contains(app->as_string())&&commandCatalog.size()>=128)return json::object{{"error","Command catalog is full"}};
        auto candidate=commandCatalog;candidate[app->as_string()]=*commands;
        if(json::serialize(candidate).size()>=1024*1024)return json::object{{"error","Command catalog exceeds the response size limit"}};
        commandCatalog=std::move(candidate);return json::object{{"ok",true}};
    }
    if(op=="setConfig"){
        auto config=object->if_contains("config");auto c=config?parseConfig(*config):nullptr;
        if(!c)return json::object{{"error","Invalid version 1 configuration"}};
        std::string error;
        {std::lock_guard lock(documentMutex);if(!writeSettings(*config,error))return json::object{{"error",error}};document=*config;}
        webServer->configure(c->web);
        Configuration* ptr=c.release();
        // Configuration changes execute between reports, never while decoding one.
        loop.sync([ptr]{resetFocus();configuration.reset(ptr);selectProfile();});
        return json::object{{"ok",true}};
    }
    return json::object{{"error","Unknown operation"}};
}
void controlLoop(Socket fd) {
    for(;;){Socket client=accept(fd,nullptr,nullptr);if(client==INVALID_SOCKET){if(socketError()==WSAEINTR)continue;return;}
        socketOptions(client);sn::ProcessIdentity identity;
        DWORD pid=peerProcess(client);if(!pid||!sameUser(pid,identity)){closesocket(client);continue;}
        setNonblocking(client,true);
        const uint64_t deadline=now()+2000000000;
        std::string input;bool complete=false;
        while(now()<deadline){
            char buffer[4096];int n=recv(client,buffer,sizeof(buffer),0);
            if(n>0){
                const auto* end=static_cast<const char*>(memchr(buffer,'\n',size_t(n)));
                input.append(buffer,end?size_t(end-buffer):size_t(n));
                if(input.size()>256*1024)break;
                if(end){complete=true;break;}
                continue;
            }
            int error=socketError();
            if(n<0&&error==WSAEINTR)continue;
            if(n<0&&error==WSAEWOULDBLOCK&&waitSocket(client,false,deadline))continue;
            break;
        }
        boost::system::error_code ec;json::value request=complete?json::parse(input,ec):json::value{};
        json::value response=complete&&!ec&&request.is_object()?handle(request):json::value(json::object{{"error","Expected a JSON object"}});
        std::string output=json::serialize(response)+"\n";
        size_t sent=0;
        while(sent<output.size()&&now()<deadline){
            int n=send(client,output.data()+sent,int(output.size()-sent),0);
            if(n>0){sent+=size_t(n);continue;}
            int error=socketError();
            if(n<0&&error==WSAEINTR)continue;
            if(n<0&&error==WSAEWOULDBLOCK&&waitSocket(client,true,deadline))continue;
            break;
        }
        shutdown(client,SD_SEND);closesocket(client);
        if(stopRequested.exchange(false))loop.post([]{loop.stop();});
    }
}

// ---- Foreground application and device arrival -------------------------
void updateFocus(DWORD pid) {
    auto identity=sn::processIdentity(pid);
    std::string app=identity.executable.empty()?"":executableName(identity.executable);
    loop.post([pid,identity,app]{
        if(foregroundPID!=pid||foregroundIdentity.birth!=identity.birth){
            resetFocus();foregroundPID=pid;foregroundIdentity=identity;foregroundApp=app;
            for(auto& p:peers)if(p.fd!=INVALID_SOCKET)resolveForeground(p);
            selectProfile();
        }
    });
}
void CALLBACK foregroundChanged(HWINEVENTHOOK,DWORD,HWND window,LONG,LONG,DWORD,DWORD) {
    DWORD pid=0;if(window)GetWindowThreadProcessId(window,&pid);
    if(pid)updateFocus(pid);
}
LRESULT CALLBACK shellWindow(HWND window,UINT message,WPARAM wParam,LPARAM lParam) {
    if(message==WM_DEVICECHANGE&&(wParam==DBT_DEVICEARRIVAL||wParam==DBT_DEVICEREMOVECOMPLETE)){loop.post(scanDevices);return TRUE;}
    if(message==WM_QUERYENDSESSION)return TRUE;
    if(message==WM_ENDSESSION&&wParam){loop.post([]{loop.stop();});return 0;}
    return DefWindowProcW(window,message,wParam,lParam);
}
// Window-station work (foreground hook, device notifications) needs a thread
// with a message loop. It only posts work to the input loop.
void shellThread() {
    WNDCLASSW type{};type.lpfnWndProc=shellWindow;type.hInstance=GetModuleHandleW(nullptr);type.lpszClassName=L"AxialServiceShell";
    RegisterClassW(&type);
    // A top-level hidden window (not message-only) receives WM_ENDSESSION.
    HWND window=CreateWindowExW(0,type.lpszClassName,L"Axial service",0,0,0,0,0,nullptr,nullptr,type.hInstance,nullptr);
    if(!mockMode){
        DEV_BROADCAST_DEVICEINTERFACE_W filter{};filter.dbcc_size=sizeof(filter);filter.dbcc_devicetype=DBT_DEVTYP_DEVICEINTERFACE;HidD_GetHidGuid(&filter.dbcc_classguid);
        RegisterDeviceNotificationW(window,&filter,DEVICE_NOTIFY_WINDOW_HANDLE);
    }
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND,EVENT_SYSTEM_FOREGROUND,nullptr,foregroundChanged,0,0,WINEVENT_OUTOFCONTEXT|WINEVENT_SKIPOWNPROCESS);
    if(HWND foreground=GetForegroundWindow())foregroundChanged(nullptr,0,foreground,0,0,0,0);
    MSG message;while(GetMessageW(&message,nullptr,0,0)>0){TranslateMessage(&message);DispatchMessageW(&message);}
}
BOOL WINAPI consoleControl(DWORD){loop.post([]{loop.stop();});Sleep(5000);return TRUE;}
}

int main(int argc,char** argv) {
    bool appOwned=false;
    for(int i=1;i<argc;++i){std::string arg=argv[i];if(arg=="--mock")mockMode=true;else if(arg=="--app-owned")appOwned=true;else{fprintf(stderr,"usage: axial-service [--mock] [--app-owned]\n");return 2;}}
    if(!winsock()){fprintf(stderr,"Winsock is unavailable\n");return 1;}
    serviceUser=userSID();if(serviceUser.empty()){fprintf(stderr,"Cannot identify the current user\n");return 1;}
    HANDLE owner=nullptr;
    if(appOwned){
        auto self=sn::processIdentity(GetCurrentProcessId());auto parent=sn::processIdentity(self.parent);
        // The parent must be older than this process, or its PID was reused.
        if(parent.pid&&parent.birth<=self.birth)owner=OpenProcess(SYNCHRONIZE,FALSE,parent.pid);
        if(!owner){fprintf(stderr,"An owning app is required\n");return 2;}
    }
    auto path=socketPath();auto parent=path.substr(0,path.find_last_of("\\/"));
    if(!secureDirectory(parent)){fprintf(stderr,"Unsafe socket directory\n");return 1;}
    HANDLE lock=CreateFileW(wide(path+".lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(lock==INVALID_HANDLE_VALUE){fprintf(stderr,"Axial already running or socket directory unavailable\n");return 1;}
    Socket events=listener(false),controls=listener(true);
    if(events==INVALID_SOCKET||controls==INVALID_SOCKET){fprintf(stderr,"listen failed: %d\n",socketError());return 1;}
    keyWorker=new Worker;outputWorker=new Worker;
    auto custom=environment("AXIAL_CONFIG");
    settingsPath=custom.empty()?dataDirectory()+"\\settings.json":custom;
    {std::ifstream file(std::filesystem::path(wide(settingsPath)),std::ios::binary);
        if(file){std::stringstream text;text<<file.rdbuf();boost::system::error_code ec;document=json::parse(text.str(),ec);if(ec)document=nullptr;}}
    configuration=parseConfig(document);
    if(!configuration){document=json::object{{"version",1},{"profiles",json::object{{"*",json::object{}}}}};configuration=parseConfig(document);}
    webServer=std::make_unique<WebServer>();webServer->configure(configuration->web);
    selectProfile();
    HANDLE listenerEvent=WSACreateEvent();WSAEventSelect(events,listenerEvent,FD_ACCEPT);
    loop.add(listenerEvent,[events,listenerEvent]{acceptEvents(events,listenerEvent);});
    if(owner)loop.add(owner,[]{loop.stop();}); // A crashed app must not leave a headless driver.
    std::thread(controlLoop,controls).detach();
    std::thread(shellThread).detach();
    SetConsoleCtrlHandler(consoleControl,TRUE);
    loop.post(scanDevices);
    fprintf(stderr,"Axial %s listening at %s\n",mockMode?"mock service":"HID service",path.c_str());
    loop.run();
    stopping=true;
    // Orderly shutdown: release held input, switch LEDs off and remove sockets.
    resetFocus();for(auto& p:peers)closePeer(p);
    for(auto& h:hidDevices)if(h.active())setLED(h,false);
    outputWorker->drain();keyWorker->post([]{drainKeys();clearHeld();});keyWorker->drain();
    closesocket(events);closesocket(controls);
    DeleteFileW(wide(socketPath()).c_str());DeleteFileW(wide(socketPath(true)).c_str());
    CloseHandle(lock);DeleteFileW(wide(path+".lock").c_str());
    fflush(stderr);
    // Worker threads are intentionally left to process exit.
    webServer.reset();
    ExitProcess(0);
}
