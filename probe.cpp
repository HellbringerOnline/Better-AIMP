#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "apiDecoders.h"
#include "apiGUI.h"
#include "apiMusicLibrary.h"
#include "apiOptions.h"
#include "apiPlayer.h"
#include "apiPlugin.h"
#include "apiSkins.h"
#include "apiVisuals.h"
#include "cyan-orange-palette.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {
constexpr std::array<int, 5> fftMultipliers{1, 2, 4, 8, 16};
constexpr int minAdaptiveFftSize = 256;
constexpr int maxAdaptiveFftSize = 4096;
constexpr int maxFftSize = maxAdaptiveFftSize * fftMultipliers.back();
constexpr int decodeBlockFrames = 4096;
constexpr int baseStripHeight = 35;
constexpr int maxHeightMultiplier = 4;
constexpr int logPercentStep = 5;
constexpr int logScaleMax = 100 / logPercentStep;
constexpr double minimumDisplayDb = -68;
constexpr double maximumDisplayDb = -15;
constexpr int paletteLevels = 512;
constexpr double pi = 3.141592653589793;
constexpr GUID iidUnknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
IAIMPCore* core;
IAIMPServicePlayer* player;
IAIMPServiceAudioDecoders* decoders;
IAIMPServiceFileInfo* fileInfo;
IAIMPServiceConfig* config;
IAIMPServiceOptionsDialog* optionsDialog;
IAIMPUIMode* uiMode;
std::wstring skinSettingsPath;

// Keep the orange index stable for profiles saved with the earlier palette list.
enum class PaletteMode : UINT8 { Gray = 0, Orange = 1 };
constexpr std::array paletteNames{L"Серая", L"Оранжевая"};

enum class ChannelMode : UINT8 { Both, Left, Right };
constexpr std::array channelNames{L"Оба", L"Левый", L"Правый"};

enum class WindowFunction : UINT8 { BlackmanHarris, Hann, Triangular, Hamming, Blackman, Welch };
constexpr std::array windowNames{L"Blackman–Harris", L"Hann", L"Triangular", L"Hamming",
    L"Blackman", L"Welch (Gaussian)"};

struct SpectrumSettings {
    UINT16 multiplier;
    WindowFunction window;
    UINT8 height;
    UINT8 followTrack = 0;
    UINT8 logPercent = 60;
    ChannelMode channel = ChannelMode::Both;
    PaletteMode palette = PaletteMode::Gray;

    bool operator==(const SpectrumSettings&) const = default;

    bool sameAnalysis(const SpectrumSettings& other) const {
        return multiplier == other.multiplier && window == other.window && height == other.height &&
            logPercent == other.logPercent && channel == other.channel;
    }
};

constexpr SpectrumSettings defaultSettings{4, WindowFunction::BlackmanHarris, 3};
constexpr wchar_t multiplierKey[] = L"StaticSpectrogramProbe\\FftMultiplier";
constexpr wchar_t windowKey[] = L"StaticSpectrogramProbe\\WindowFunction";
constexpr wchar_t followKey[] = L"StaticSpectrogramProbe\\FollowPlayingTrack";
constexpr wchar_t heightKey[] = L"StaticSpectrogramProbe\\HeightMultiplier";
constexpr wchar_t logPercentKey[] = L"StaticSpectrogramProbe\\LogPercent";
constexpr wchar_t channelKey[] = L"StaticSpectrogramProbe\\ChannelMode";
constexpr wchar_t paletteKey[] = L"StaticSpectrogramProbe\\Palette";
std::atomic<SpectrumSettings> settings{defaultSettings};
std::atomic<bool> spectrumActive{false};
std::atomic<bool> switchingLayout{false};

template <typename T>
HRESULT query(T* instance, REFIID id, REFIID implemented, void** result) {
    if (result == nullptr) return E_POINTER;
    *result = nullptr;
    if (!IsEqualGUID(id, iidUnknown) && !IsEqualGUID(id, implemented)) return E_NOINTERFACE;
    *result = instance;
    instance->AddRef();
    return S_OK;
}

struct ReleaseAimpObject {
    void operator()(IUnknown* object) const { object->Release(); }
};

template <typename T>
using AimpPtr = std::unique_ptr<T, ReleaseAimpObject>;

AimpPtr<IAIMPString> makeString(const wchar_t* value) {
    IAIMPString* object = nullptr;
    if (FAILED(core->CreateObject(IID_IAIMPString, reinterpret_cast<void**>(&object)))) return {};
    AimpPtr<IAIMPString> result(object);
    if (FAILED(result->SetData(const_cast<wchar_t*>(value), static_cast<INT32>(std::wcslen(value))))) return {};
    return result;
}

SpectrumSettings loadSettings() {
    if (!config) return defaultSettings;
    const auto readInt = [](const wchar_t* key, INT32 fallback) {
        auto path = makeString(key);
        INT32 value;
        return path && SUCCEEDED(config->GetValueAsInt32(path.get(), &value)) ? value : fallback;
    };
    SpectrumSettings result = defaultSettings;
    const int multiplier = readInt(multiplierKey, result.multiplier);
    if (std::find(fftMultipliers.begin(), fftMultipliers.end(), multiplier) != fftMultipliers.end())
        result.multiplier = multiplier;
    const int window = readInt(windowKey, static_cast<int>(result.window));
    if (window >= 0 && static_cast<size_t>(window) < windowNames.size())
        result.window = static_cast<WindowFunction>(window);
    const int height = readInt(heightKey, result.height);
    if (height >= 1 && height <= maxHeightMultiplier) result.height = height;
    result.followTrack = readInt(followKey, result.followTrack) == 1;
    const int percent = std::clamp(readInt(logPercentKey, result.logPercent), 0, 100);
    result.logPercent = logPercentStep * ((percent + logPercentStep / 2) / logPercentStep);
    const int channel = readInt(channelKey, static_cast<int>(result.channel));
    if (channel >= 0 && channel < static_cast<int>(channelNames.size()))
        result.channel = static_cast<ChannelMode>(channel);
    const int palette = readInt(paletteKey, static_cast<int>(result.palette));
    if (palette >= 0 && palette < static_cast<int>(paletteNames.size()))
        result.palette = static_cast<PaletteMode>(palette);
    return result;
}

void focusPlayingFileInLibrary() {
    // The library SDK exposes the table for reading. Resolve the built-in focus action by name.
    const auto runtime = GetModuleHandleW(L"AIMP.Runtime.dll");
    if (!runtime) return;
    const auto make = std::bit_cast<void (*)(void**, const wchar_t*, int)>(GetProcAddress(runtime,
        "_ZN6System18_UStrFromPWCharLenERNS_13UnicodeStringEPwi"));
    const auto clear = std::bit_cast<void (*)(void**)>(GetProcAddress(runtime, "_ZN6System8_UStrClrEPv"));
    const auto findForm = std::bit_cast<void* (*)(void*)>(GetProcAddress(runtime,
        "_ZN6System7Classes19FindGlobalComponentENS_13UnicodeStringE"));
    const auto findComponent = std::bit_cast<void* (*)(void*, void*)>(GetProcAddress(runtime,
        "_ZN6System7Classes10TComponent13FindComponentENS_13UnicodeStringE"));
    const auto execute = std::bit_cast<bool (*)(void*)>(GetProcAddress(runtime,
        "_ZN3Vcl8Actnlist13TCustomAction7ExecuteEv"));
    if (!make || !clear || !findForm || !findComponent || !execute) return;

    void* name = nullptr;
    constexpr wchar_t formName[] = L"AIMPMainForm";
    make(&name, formName, std::size(formName) - 1);
    void* form = findForm(name);
    clear(&name);
    if (!form) return;
    constexpr wchar_t actionName[] = L"acPlayableFileFindInML";
    make(&name, actionName, std::size(actionName) - 1);
    void* action = findComponent(form, name);
    clear(&name);
    if (action) execute(action);
}

class LibraryTrackFocus {
    static constexpr wchar_t windowClass[] = L"BetterAIMP.LibraryTrackFocus";
    static constexpr UINT_PTR timerId = 1;
    static constexpr UINT pollIntervalMs = 200;
    static constexpr ULONGLONG restoreTimeoutMs = 2000;
    AimpPtr<IAIMPServiceMusicLibraryUI> library;
    AimpPtr<IAIMPPlaylistItem> track;
    AimpPtr<IAIMPString> filename;
    std::wstring folder;
    std::wstring playingFolder;
    ULONGLONG restoreUntil = 0;
    HWND timerWindow = nullptr;

    static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_NCCREATE) {
            const auto create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        } else if (message == WM_TIMER && wParam == timerId) {
            auto self = reinterpret_cast<LibraryTrackFocus*>(GetWindowLongPtrW(window, GWLP_USERDATA));
            self->update();
            return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    bool containsPlayingFile(DWORD flags) const {
        IAIMPMLFileList* rawFiles = nullptr;
        library->GetFiles(flags, &rawFiles);
        AimpPtr<IAIMPMLFileList> files(rawFiles);
        if (!files) return false;
        const auto* playingName = filename->GetData();
        const auto length = filename->GetLength();
        const auto count = files->GetCount();
        for (INT32 index = 0; index < count; ++index) {
            IAIMPString* rawName = nullptr;
            files->GetFileName(index, &rawName);
            AimpPtr<IAIMPString> name(rawName);
            if (name && name->GetLength() == length &&
                CompareStringOrdinal(name->GetData(), length, playingName, length, TRUE) == CSTR_EQUAL) return true;
        }
        return false;
    }

    void update() {
        if (switchingLayout.load()) return;
        IAIMPPlaylistItem* rawTrack = nullptr;
        if (player->GetState() != AIMP_PLAYER_STATE_STOPPED) player->GetPlaylistItem(&rawTrack);
        AimpPtr<IAIMPPlaylistItem> currentTrack(rawTrack);
        if (currentTrack.get() != track.get()) {
            track = std::move(currentTrack);
            filename.reset();
            playingFolder.clear();
            restoreUntil = 0;
        }
        if (!track) return;
        if (!filename) {
            IAIMPString* rawName = nullptr;
            track->GetValueAsObject(AIMP_PLAYLISTITEM_PROPID_FILENAME, IID_IAIMPString,
                reinterpret_cast<void**>(&rawName));
            filename.reset(rawName);
        }
        if (!filename || !filename->GetLength()) return;

        IAIMPString* rawPath = nullptr;
        library->GetGroupingFilterPath(&rawPath);
        AimpPtr<IAIMPString> path(rawPath);
        if (!path) return;
        const std::wstring_view currentFolder(path->GetData(), path->GetLength());
        const auto now = GetTickCount64();
        if (currentFolder != folder) {
            folder.assign(currentFolder);
            restoreUntil = !playingFolder.empty() && folder == playingFolder ? now + restoreTimeoutMs : 0;
        }
        if (folder.empty()) return;
        if (playingFolder.empty()) {
            if (containsPlayingFile(AIMPML_GETFILES_FLAGS_FOCUSED)) playingFolder = folder;
            return;
        }
        if (!restoreUntil) return;
        if (now >= restoreUntil || containsPlayingFile(AIMPML_GETFILES_FLAGS_FOCUSED)) {
            restoreUntil = 0;
            return;
        }
        if (!containsPlayingFile(AIMPML_GETFILES_FLAGS_ALL)) return;
        restoreUntil = 0;
        focusPlayingFileInLibrary();
    }

public:
    void setEnabled(bool enabled) {
        if (enabled == (timerWindow != nullptr)) return;
        const auto module = reinterpret_cast<HINSTANCE>(&__ImageBase);
        if (!enabled) {
            DestroyWindow(std::exchange(timerWindow, nullptr));
            UnregisterClassW(windowClass, module);
            track.reset();
            filename.reset();
            library.reset();
            folder.clear();
            playingFolder.clear();
            restoreUntil = 0;
            return;
        }

        IAIMPServiceMusicLibraryUI* rawService = nullptr;
        core->QueryInterface(IID_IAIMPServiceMusicLibraryUI, reinterpret_cast<void**>(&rawService));
        AimpPtr<IAIMPServiceMusicLibraryUI> service(rawService);
        if (!service) return;
        WNDCLASSW type{};
        type.hInstance = module;
        type.lpfnWndProc = windowProc;
        type.lpszClassName = windowClass;
        if (!RegisterClassW(&type)) return;
        const auto window = CreateWindowExW(0, windowClass, nullptr, 0, 0, 0, 0, 0,
            HWND_MESSAGE, nullptr, module, this);
        if (window && SetTimer(window, timerId, pollIntervalMs, nullptr)) {
            library = std::move(service);
            timerWindow = window;
        } else {
            if (window) DestroyWindow(window);
            UnregisterClassW(windowClass, module);
        }
    }
};

LibraryTrackFocus libraryTrackFocus;

struct SpectralWindow {
    int size = 0;
    WindowFunction function = WindowFunction::BlackmanHarris;
    std::array<unsigned, maxFftSize / 2> reversed{};
    std::array<double, maxFftSize> weights{};
    std::array<double, maxFftSize / 2> real{}, imaginary{}, cosines{}, sines{};

    void configure(int fftSize, WindowFunction window) {
        if (size == fftSize && function == window) return;
        const bool sizeChanged = size != fftSize;
        size = fftSize;
        function = window;
        const int half = fftSize / 2;
        for (int i = 0; i <= half; ++i) {
            const double a = pi * i / half;
            const double b = pi * i / (half - 1);
            switch (window) {
                case WindowFunction::Triangular: weights[i] = static_cast<double>(i) / half; break;
                case WindowFunction::Hann: weights[i] = .5 * (1 - std::cos(a)); break;
                case WindowFunction::Hamming: weights[i] = i ? .54 - .46 * std::cos(b) : 0; break;
                case WindowFunction::Blackman:
                    weights[i] = .42 - .50 * std::cos(a) + .08 * std::cos(2 * a);
                    break;
                case WindowFunction::Welch: {
                    const double offset = static_cast<double>(i - (half - 1)) / half;
                    weights[i] = i ? 1 - offset * offset : 0;
                    break;
                }
                case WindowFunction::BlackmanHarris:
                    weights[i] = i ? .35875 - .48829 * std::cos(b) +
                        .14128 * std::cos(2 * b) - .01168 * std::cos(3 * b) : 0;
                    break;
            }
            if (i > 0 && i < half) weights[fftSize - i] = weights[i];
        }
        double sum = 0;
        for (int i = 0; i < fftSize; ++i) sum += weights[i];
        const double gain = 2 / sum;
        for (int i = 0; i < fftSize; ++i) weights[i] *= gain;
        if (!sizeChanged) return;
        for (int i = 0; i < fftSize / 2; ++i) {
            reversed[i] = (reversed[i / 2] >> 1) | ((i & 1) * (fftSize / 4));
            cosines[i] = std::cos(-2 * pi * i / fftSize);
            sines[i] = std::sin(-2 * pi * i / fftSize);
        }
    }

    template <bool keepMaximum = false>
    void computePower(const std::array<double, maxFftSize>& samples,
        std::array<double, maxFftSize / 2 + 1>& peaks) {
        // Pack even and odd real samples into a single complex FFT of half the length.
        const int pairs = size / 2;
        for (int i = 0; i < pairs; ++i) {
            real[reversed[i]] = weights[2 * i] * samples[2 * i];
            imaginary[reversed[i]] = weights[2 * i + 1] * samples[2 * i + 1];
        }
        for (int span = 2; span <= pairs; span *= 2) {
            const int half = span / 2;
            const int stride = size / span;
            for (int block = 0; block < pairs; block += span) {
                for (int offset = 0; offset < half; ++offset) {
                    const int start = block + offset;
                    const int end = start + half;
                    const int twiddle = offset * stride;
                    const double re = cosines[twiddle] * real[end] - sines[twiddle] * imaginary[end];
                    const double im = sines[twiddle] * real[end] + cosines[twiddle] * imaginary[end];
                    real[end] = real[start] - re;
                    imaginary[end] = imaginary[start] - im;
                    real[start] += re;
                    imaginary[start] += im;
                }
            }
        }
        const auto storePower = [&](int bin, double re, double im) {
            const double power = re * re + im * im;
            if constexpr (keepMaximum) peaks[bin] = std::max(peaks[bin], power);
            else peaks[bin] = power;
        };
        storePower(0, real[0] + imaginary[0], 0);
        storePower(pairs, real[0] - imaginary[0], 0);
        storePower(pairs / 2, real[pairs / 2], imaginary[pairs / 2]);
        // Recover the even/odd spectra from each conjugate pair before combining their powers.
        for (int bin = 1; bin < pairs / 2; ++bin) {
            const int mirror = pairs - bin;
            const double evenRe = .5 * (real[bin] + real[mirror]);
            const double evenIm = .5 * (imaginary[bin] - imaginary[mirror]);
            const double oddRe = .5 * (imaginary[bin] + imaginary[mirror]);
            const double oddIm = .5 * (real[mirror] - real[bin]);
            const double re = cosines[bin] * oddRe - sines[bin] * oddIm;
            const double im = sines[bin] * oddRe + cosines[bin] * oddIm;
            storePower(bin, evenRe + re, evenIm + im);
            storePower(mirror, evenRe - re, evenIm - im);
        }
    }
};

constexpr DWORD darkBackground = 0x282828;
constexpr DWORD lightBackground = 0xffffff;

constexpr int colorLuma(DWORD color) {
    return 299 * ((color >> 16) & 255) + 587 * ((color >> 8) & 255) + 114 * (color & 255);
}

constexpr DWORD interpolateColor(DWORD from, DWORD to, int position, int range) {
    const auto channel = [=](int shift) {
        const auto start = (from >> shift) & 255;
        const auto end = (to >> shift) & 255;
        return ((start * (range - position) + end * position + range / 2) / range) << shift;
    };
    return channel(16) | channel(8) | channel(0);
}

constexpr auto makePalette(DWORD background, bool light, PaletteMode mode) {
    std::array<std::uint32_t, paletteLevels> palette{};
    constexpr int range = paletteLevels - 1;
    const DWORD peak = light ? 0x484848 : 0xfafafa;
    constexpr int lastOrangeSample = static_cast<int>(cyanOrangePalette.size()) - 1;
    for (int i = 0; i < paletteLevels; ++i) {
        DWORD color;
        if (mode == PaletteMode::Gray) {
            color = interpolateColor(background, peak, i, range);
        } else if (light) {
            const std::array<DWORD, 5> stops{background, 0xffe2c4, 0xf69b46, 0xc4471a, peak};
            constexpr int lastSegment = static_cast<int>(stops.size()) - 2;
            const int position = i * (lastSegment + 1);
            const int segment = std::min(position / range, lastSegment);
            color = interpolateColor(stops[segment], stops[segment + 1], position - segment * range, range);
        } else if (i < static_cast<int>(cyanOrangeDarkTransition.size())) {
            color = cyanOrangeDarkTransition[i];
        } else {
            const int position = i * lastOrangeSample;
            const int index = position / range;
            const int next = std::min(index + 1, lastOrangeSample);
            color = interpolateColor(cyanOrangePalette[index], cyanOrangePalette[next], position % range, range);
        }
        constexpr int highlightStart = 448;
        if (mode == PaletteMode::Orange && !light && i > highlightStart)
            color = interpolateColor(color, peak, i - highlightStart, range - highlightStart);
        palette[i] = i == 0 || color == 0 ? background : color;
    }
    return palette;
}

constexpr auto darkCyanOrange = makePalette(darkBackground, false, PaletteMode::Orange);
static_assert(darkCyanOrange.front() == darkBackground);
static_assert(darkCyanOrange.back() == makePalette(darkBackground, false, PaletteMode::Gray).back());
static_assert(makePalette(lightBackground, true, PaletteMode::Orange).back() ==
    makePalette(lightBackground, true, PaletteMode::Gray).back());
static_assert(std::all_of(darkCyanOrange.begin(), darkCyanOrange.end(),
    [](DWORD color) { return colorLuma(color) >= colorLuma(darkBackground); }));

DWORD samplePlayerBackground() {
    HWND mainWindow = nullptr;
    EnumWindows([](HWND window, LPARAM output) -> BOOL {
        DWORD process = 0;
        GetWindowThreadProcessId(window, &process);
        wchar_t className[32]{};
        if (process != GetCurrentProcessId() || !IsWindowVisible(window) || IsIconic(window) ||
            !GetClassNameW(window, className, static_cast<int>(std::size(className))) ||
            std::wcscmp(className, L"TAIMPMainForm") != 0) return TRUE;
        *reinterpret_cast<HWND*>(output) = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&mainWindow));
    if (!mainWindow) return CLR_INVALID;
    RECT bounds{};
    if (!GetWindowRect(mainWindow, &bounds)) return CLR_INVALID;
    const int width = bounds.right - bounds.left;
    const int y = MulDiv(25, GetDpiForWindow(mainWindow), 96);
    if (width < 120 || y <= 0 || bounds.bottom - bounds.top <= y) return CLR_INVALID;

    const HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return CLR_INVALID;
    const HBITMAP bitmap = CreateBitmap(width, y + 1, 1, 32, nullptr);
    DWORD result = CLR_INVALID;
    if (bitmap) {
        const HGDIOBJ previous = SelectObject(dc, bitmap);
        if (previous && PrintWindow(mainWindow, dc, PW_RENDERFULLCONTENT)) {
            const COLORREF first = GetPixel(dc, width / 4, y);
            const COLORREF middle = GetPixel(dc, width / 2, y);
            const COLORREF last = GetPixel(dc, 3 * width / 4, y);
            const COLORREF sample = first == middle || first == last ? first :
                middle == last ? middle : CLR_INVALID;
            // A failed or blank layered-window capture can return black.
            if (sample != CLR_INVALID && sample != 0)
                result = RGB(GetBValue(sample), GetGValue(sample), GetRValue(sample));
        }
        if (previous) SelectObject(dc, previous);
        DeleteObject(bitmap);
    }
    DeleteDC(dc);
    return result;
}

enum class TrackRangeStatus { Ready, AwaitingMetadata, Invalid };

struct TrackRange {
    double start = 0;
    double end = 0;
};

TrackRangeStatus readTrackRange(IAIMPString* uri, IAIMPPlaylistItem* item, TrackRange& range) {
    IAIMPVirtualFile* rawTrack = nullptr;
    const HRESULT result = fileInfo->GetVirtualFile(uri, 0, &rawTrack);
    AimpPtr<IAIMPVirtualFile> track(rawTrack);
    if (result != S_OK || !track) return TrackRangeStatus::Ready;

    double start = 0, end = 0;
    const HRESULT hasStart = track->GetValueAsFloat(AIMP_VIRTUALFILE_PROPID_CLIPSTART, &start);
    const HRESULT hasEnd = track->GetValueAsFloat(AIMP_VIRTUALFILE_PROPID_CLIPFINISH, &end);
    if (hasStart == E_NOTIMPL && hasEnd == E_NOTIMPL) return TrackRangeStatus::Ready;
    if (FAILED(hasStart)) return TrackRangeStatus::AwaitingMetadata;
    if (!std::isfinite(start) || start < 0) return TrackRangeStatus::Invalid;
    if (FAILED(hasEnd) || end <= 0) {
        IAIMPFileInfo* rawInfo = nullptr;
        const HRESULT infoResult = item->GetValueAsObject(AIMP_PLAYLISTITEM_PROPID_FILEINFO,
            IID_IAIMPFileInfo, reinterpret_cast<void**>(&rawInfo));
        AimpPtr<IAIMPFileInfo> info(rawInfo);
        double duration = 0;
        if (FAILED(infoResult) || !info ||
            FAILED(info->GetValueAsFloat(AIMP_FILEINFO_PROPID_DURATION, &duration)) ||
            !std::isfinite(duration) || duration <= 0) return TrackRangeStatus::AwaitingMetadata;
        end = start + duration;
    }
    if (!std::isfinite(end) || end <= start) return TrackRangeStatus::Invalid;
    range = {start, end};
    return TrackRangeStatus::Ready;
}

class Visualization final : public IAIMPExtensionEmbeddedVisualization {
    using Clock = std::chrono::steady_clock;
    static constexpr int metadataAttemptLimit = 6;
    static constexpr auto metadataRetryInterval = std::chrono::milliseconds(500);
    LONG references = 1;
    int width = 0;
    int height = 0;
    int plotHeight = 0;
    bool hasImage = false;
    AimpPtr<IAIMPPlaylistItem> activeTrack;
    Clock::time_point nextMetadataAttempt{};
    int metadataAttemptsLeft = 0;
    AimpPtr<IAIMPAudioDecoder> decoder;
    INT64 frames = 0;
    INT32 channels = 0;
    INT32 format = 0;
    int frameBytes = 0;
    int columns = 0;
    int nextColumn = 0;
    int columnStep = 0;
    bool initialPass = false;
    INT64 clipStart = 0;
    INT64 windowStart = 0;
    INT64 unreadFrames = 0;
    int decodedFrames = 0;
    int decodedOffset = 0;
    std::array<short, decodeBlockFrames * 2> pcm{};
    std::array<float, decodeBlockFrames * 2> floating{};
    std::array<double, maxFftSize> samples{}, rightSamples{};
    std::array<double, maxFftSize / 2 + 1> peaks{};
    std::vector<int> bandEndBins;
    std::vector<DWORD> pixels;
    SpectralWindow spectralWindow;
    std::array<std::uint32_t, paletteLevels> palette = makePalette(darkBackground, false, defaultSettings.palette);
    PaletteMode renderedPalette = defaultSettings.palette;
    DWORD spectrumBackground = darkBackground;
    int cursorBrush = WHITE_BRUSH;
    std::vector<UINT16> pixelLevels;
    bool samplingTheme = false;
    Clock::time_point nextThemeRead{};
    static constexpr UINT unknownAppearance = static_cast<UINT>(-1);
    UINT skinAppearance = unknownAppearance;
    DWORD capturedBackground = CLR_INVALID;
    SpectrumSettings analysisSettings = defaultSettings;

    void discardTrack() {
        decoder.reset();
        activeTrack.reset();
        metadataAttemptsLeft = 0;
        hasImage = false;
    }

    bool beginAnalysis(IAIMPString* uri, TrackRange range) {
        IAIMPAudioDecoder* rawDecoder = nullptr;
        const HRESULT result = decoders->CreateDecoderForFileURI(uri,
            AIMP_DECODER_FLAGS_FORCE_CREATE_INSTANCE, nullptr, &rawDecoder);
        AimpPtr<IAIMPAudioDecoder> source(rawDecoder);
        INT32 rate = 0;
        if (FAILED(result) || !source || !source->GetStreamInfo(&rate, &channels, &format)) return false;
        const bool isFloat = format == AIMP_DECODER_SAMPLEFORMAT_32BITFLOAT;
        if (!source->IsSeekable() || rate < 12000 || channels < 1 || channels > 2 ||
            (!isFloat && format != AIMP_DECODER_SAMPLEFORMAT_16BIT)) return false;
        frameBytes = channels * (isFloat ? 4 : 2);
        const INT64 streamFrames = source->GetSize() / frameBytes;
        if (streamFrames <= 0) return false;
        clipStart = 0;
        frames = streamFrames;
        if (range.end > 0) {
            constexpr double toleranceSeconds = 1;
            const double streamDuration = static_cast<double>(streamFrames) / rate;
            // Some decoders already return only the selected segment.
            const bool decoderClipped = range.end > streamDuration &&
                std::abs(streamDuration - (range.end - range.start)) <= toleranceSeconds;
            if (!decoderClipped) {
                if (range.start >= streamDuration || range.end > streamDuration + toleranceSeconds) return false;
                clipStart = std::llround(range.start * rate);
                const INT64 endFrame = range.end >= streamDuration ? streamFrames : std::llround(range.end * rate);
                frames = endFrame - clipStart;
                if (frames <= 0) return false;
            }
        }
        decoder = std::move(source);
        columns = static_cast<int>(std::min<INT64>(width, frames));
        // Aim for a window a quarter as long as the time represented by one column.
        const double targetSize = static_cast<double>(frames) / columns / 4;
        int adaptiveSize = minAdaptiveFftSize;
        while (adaptiveSize < maxAdaptiveFftSize && targetSize >= 1.5 * adaptiveSize) adaptiveSize *= 2;
        const int fftSize = adaptiveSize * analysisSettings.multiplier;
        spectralWindow.configure(fftSize, analysisSettings.window);
        const int binCount = fftSize / 2;
        const double logWeight = analysisSettings.logPercent / 100.0;
        bandEndBins.resize(plotHeight);
        for (int band = 0; band < plotHeight - 1; ++band) {
            const double x = static_cast<double>(band + 1) / (plotHeight + 1);
            const double edge = (1 - logWeight) * binCount * x + logWeight * std::pow(binCount, x);
            bandEndBins[band] = static_cast<int>(std::ceil(edge));
        }
        bandEndBins.back() = binCount + 1;
        const DWORD backgroundPixel = palette.front();
        pixels.assign(static_cast<size_t>(plotHeight) * columns, backgroundPixel);
        pixelLevels.assign(pixels.size(), 0);
        const double framesPerColumn = static_cast<double>(frames) / columns;
        initialPass = true;
        columnStep = 16 * framesPerColumn / rate < 14 ? 8 : 16;
        nextColumn = 0;
        windowStart = -2 * fftSize;
        unreadFrames = 0;
        decodedFrames = 0;
        decodedOffset = 0;
        return true;
    }

    bool moveWindow(INT64 start, bool bothChannels) {
        const int fftSize = spectralWindow.size;
        const INT64 delta = start - windowStart;
        if (delta == 0) return true;
        const int primaryChannel = channels == 2 && analysisSettings.channel == ChannelMode::Right ? 1 : 0;
        int firstSample = 0;
        if (delta > 0 && delta < fftSize) {
            firstSample = fftSize - static_cast<int>(delta);
            std::move(samples.begin() + delta, samples.begin() + fftSize, samples.begin());
            if (bothChannels)
                std::move(rightSamples.begin() + delta, rightSamples.begin() + fftSize, rightSamples.begin());
        } else {
            const INT64 readStart = std::max<INT64>(0, start);
            const INT64 byteOffset = (clipStart + readStart) * frameBytes;
            if (decoder->GetPosition() != byteOffset && !decoder->SetPosition(byteOffset)) return false;
            unreadFrames = frames - readStart;
            decodedFrames = decodedOffset = 0;
        }
        windowStart = start;
        const bool isFloat = format == AIMP_DECODER_SAMPLEFORMAT_32BITFLOAT;
        const int begin = std::clamp<INT64>(-start, firstSample, fftSize);
        const int end = std::clamp<INT64>(frames - start, begin, fftSize);
        const auto padWindow = [&](auto& window) {
            std::fill(window.begin() + firstSample, window.begin() + begin, 0);
            std::fill(window.begin() + end, window.begin() + fftSize, 0);
        };
        padWindow(samples);
        if (bothChannels) padWindow(rightSamples);
        for (int i = begin; i < end;) {
            if (decodedOffset == decodedFrames) {
                const int requested = static_cast<int>(std::min<INT64>(decodeBlockFrames, unreadFrames));
                void* buffer = isFloat ? static_cast<void*>(floating.data()) : pcm.data();
                decodedFrames = decoder->Read(buffer, requested * frameBytes) / frameBytes;
                if (decodedFrames <= 0 || decodedFrames > requested) return false;
                unreadFrames -= decodedFrames;
                decodedOffset = 0;
            }
            const int count = std::min(end - i, decodedFrames - decodedOffset);
            int index = decodedOffset * channels + primaryChannel;
            for (int j = 0; j < count; ++j, index += channels) {
                samples[i + j] = isFloat ? floating[index] : pcm[index] / 32768.0;
                if (bothChannels)
                    rightSamples[i + j] = isFloat ? floating[index + 1] : pcm[index + 1] / 32768.0;
            }
            decodedOffset += count;
            i += count;
        }
        return true;
    }

    bool analyzeWindow() {
        const int nyquistBin = spectralWindow.size / 2;
        const INT64 center = frames / columns * nextColumn + frames % columns * nextColumn / columns;
        const bool bothChannels = channels == 2 && analysisSettings.channel == ChannelMode::Both;
        if (!moveWindow(center - nyquistBin, bothChannels)) return false;
        spectralWindow.computePower(samples, peaks);
        if (bothChannels) spectralWindow.computePower<true>(rightSamples, peaks);
        for (int bin = 0; bin <= nyquistBin; ++bin) {
            peaks[bin] = 10 * std::log10(std::max(1e-14, peaks[bin]));
        }

        const int span = std::min(columnStep, columns - nextColumn);
        int firstBin = 0;
        for (int band = 0; band < plotHeight; ++band) {
            const int endBin = bandEndBins[band];
            const int count = endBin - firstBin;
            double meanDb = peaks[std::min(firstBin, nyquistBin)];
            if (count > 0) {
                double sum = 0;
                for (int bin = firstBin; bin < endBin; ++bin) sum += peaks[bin];
                meanDb = sum / count;
            }
            firstBin = endBin;
            const double level = (meanDb - minimumDisplayDb) / (maximumDisplayDb - minimumDisplayDb);
            const int colorIndex = static_cast<int>(std::clamp(level, 0.0, 1.0) * (paletteLevels - 1));
            const int y = plotHeight - 1 - band;
            const size_t pixel = static_cast<size_t>(y) * columns + nextColumn;
            std::fill_n(pixelLevels.begin() + pixel, span, colorIndex);
            std::fill_n(pixels.begin() + pixel, span, palette[colorIndex]);
        }

        // Each shorter pass fills the gaps between positions calculated on previous passes.
        nextColumn += initialPass ? columnStep : 2 * columnStep;
        while (nextColumn >= columns && columnStep > 0) {
            initialPass = false;
            columnStep /= 2;
            nextColumn = columnStep;
        }
        return true;
    }

    void analyzeNextBlock() {
        if (!decoder) return;
        const auto deadline = Clock::now() + std::chrono::milliseconds(4);
        do {
            if (!analyzeWindow()) {
                decoder.reset();
                hasImage = false;
                return;
            }
        } while (columnStep > 0 && Clock::now() < deadline);
        if (columnStep == 0) decoder.reset();
    }

    void updateImage(Clock::time_point now) {
        IAIMPPlaylistItem* rawItem = nullptr;
        const HRESULT itemResult = player->GetState() == AIMP_PLAYER_STATE_STOPPED ?
            S_FALSE : player->GetPlaylistItem(&rawItem);
        AimpPtr<IAIMPPlaylistItem> item(rawItem);
        if (FAILED(itemResult) || !item) {
            discardTrack();
            return;
        }
        if (item.get() != activeTrack.get()) {
            discardTrack();
            activeTrack = std::move(item);
            metadataAttemptsLeft = metadataAttemptLimit;
            nextMetadataAttempt = now;
        }
        if (metadataAttemptsLeft == 0 || now < nextMetadataAttempt) return;
        --metadataAttemptsLeft;
        nextMetadataAttempt = now + metadataRetryInterval;

        IAIMPString* rawUri = nullptr;
        const HRESULT result = activeTrack->GetValueAsObject(AIMP_PLAYLISTITEM_PROPID_FILENAME,
            IID_IAIMPString, reinterpret_cast<void**>(&rawUri));
        AimpPtr<IAIMPString> uri(rawUri);
        if (FAILED(result) || !uri) return;
        const int length = uri->GetLength();
        if (length <= 0) return;

        const wchar_t* path = uri->GetData();
        TrackRange range;
        auto status = TrackRangeStatus::Invalid;
        if (path && length >= 3 && path[1] == L':' && path[2] == L'\\') {
            // AIMP appends :<track> to the container path for a virtual file.
            status = std::wmemchr(path + 3, L':', length - 3) ?
                readTrackRange(uri.get(), activeTrack.get(), range) : TrackRangeStatus::Ready;
        }
        if (status == TrackRangeStatus::AwaitingMetadata) return;
        metadataAttemptsLeft = 0;
        if (status == TrackRangeStatus::Ready) hasImage = beginAnalysis(uri.get(), range);
    }

public:
    HRESULT WINAPI QueryInterface(REFIID id, void** result) override {
        return query<IAIMPExtensionEmbeddedVisualization>(this, id,
            IID_IAIMPExtensionEmbeddedVisualization, result);
    }
    ULONG WINAPI AddRef() override { return InterlockedIncrement(&references); }
    ULONG WINAPI Release() override { return InterlockedDecrement(&references); }
    DWORD WINAPI GetFlags() override { return AIMP_VISUAL_FLAGS_NOT_SUSPEND; }
    HRESULT WINAPI GetMaxDisplaySize(INT32*, INT32*) override { return E_FAIL; }
    HRESULT WINAPI GetName(IAIMPString** name) override {
        HRESULT result = core->CreateObject(IID_IAIMPString, reinterpret_cast<void**>(name));
        static wchar_t title[] = L"Static spectrogram probe";
        return SUCCEEDED(result) ? (*name)->SetData(title, static_cast<INT32>(std::wcslen(title))) : result;
    }
    HRESULT WINAPI Initialize(INT32 newWidth, INT32 newHeight) override {
        Resize(newWidth, newHeight);
        spectrumActive.store(true);
        return S_OK;
    }
    void WINAPI Finalize() override {
        spectrumActive.store(false);
        discardTrack();
    }
    void WINAPI Resize(INT32 newWidth, INT32 newHeight) override {
        if (newWidth != width) discardTrack();
        width = newWidth;
        height = newHeight;
    }
    void WINAPI Action(INT32 x, INT32, INT32 action) override {
        if (action != AIMP_VISUAL_ACTION_CLICK || !hasImage || width <= 1 || x < 0 || x >= width) return;
        double duration = 0;
        if (SUCCEEDED(player->GetDuration(&duration)) && duration > 0) player->SetPosition(duration * x / width);
    }
    void WINAPI Draw(HCANVAS canvas, PAIMPVisualData) override {
        if (width <= 0 || height <= 0 || switchingLayout.load()) return;
        if (samplingTheme) return;
        const auto now = Clock::now();
        DWORD background = spectrumBackground;
        if (now >= nextThemeRead) {
            nextThemeRead = now + std::chrono::seconds(1);
            if (!skinSettingsPath.empty()) {
                skinAppearance = GetPrivateProfileIntW(L"ThemeAppearanceSwitcher", L"Position",
                    -1, skinSettingsPath.c_str());
            }
            samplingTheme = true;
            const DWORD sample = samplePlayerBackground();
            samplingTheme = false;
            if (sample != CLR_INVALID) capturedBackground = sample;

            INT32 style = AIMPUI_STYLE_DARK;
            if (uiMode) uiMode->GetValueAsInt32(AIMPUI_MODE_PROPID_STYLE, &style);
            const bool savedLight = skinAppearance != unknownAppearance ?
                (skinAppearance & 1) == 0 : style == AIMPUI_STYLE_LIGHT;
            background = capturedBackground == CLR_INVALID ?
                (savedLight ? lightBackground : darkBackground) : capturedBackground;
        }
        const auto selected = settings.load();
        const int newPlotHeight = std::clamp(MulDiv(baseStripHeight * selected.height,
            GetDeviceCaps(canvas, LOGPIXELSY), 96), 1, height);
        if (!selected.sameAnalysis(analysisSettings) || plotHeight != newPlotHeight) {
            analysisSettings = selected;
            plotHeight = newPlotHeight;
            discardTrack();
        }
        if (background != spectrumBackground || selected.palette != renderedPalette) {
            spectrumBackground = background;
            renderedPalette = selected.palette;
            const bool light = colorLuma(background) >= 128000;
            cursorBrush = light ? BLACK_BRUSH : WHITE_BRUSH;
            palette = makePalette(background, light, renderedPalette);
            if (hasImage) {
                for (size_t i = 0; i < pixelLevels.size(); ++i)
                    pixels[i] = palette[pixelLevels[i]];
            }
        }
        updateImage(now);
        analyzeNextBlock();
        RECT area = {0, 0, width, height};
        const COLORREF previousBrushColor = SetDCBrushColor(canvas,
            RGB((spectrumBackground >> 16) & 255, (spectrumBackground >> 8) & 255, spectrumBackground & 255));
        FillRect(canvas, &area, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetDCBrushColor(canvas, previousBrushColor);
        if (!hasImage || initialPass) return;
        // The seek-bar display takes the center slice of AIMP's shared visualization frame.
        const int plotTop = (height - plotHeight) / 2;
        BITMAPINFO image = {};
        image.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        image.bmiHeader.biWidth = columns;
        image.bmiHeader.biHeight = -plotHeight;
        image.bmiHeader.biPlanes = 1;
        image.bmiHeader.biBitCount = 32;
        // GDI's default mode combines discarded pixels with bitwise AND.
        const int previousMode = SetStretchBltMode(canvas, COLORONCOLOR);
        StretchDIBits(canvas, 0, plotTop, width, plotHeight, 0, 0, columns, plotHeight,
            pixels.data(), &image, DIB_RGB_COLORS, SRCCOPY);
        if (previousMode != 0) SetStretchBltMode(canvas, previousMode);
        double duration = 0, position = 0;
        if (FAILED(player->GetDuration(&duration)) || duration <= 0 ||
            FAILED(player->GetPosition(&position))) return;
        const int x = static_cast<int>(position * (width - 1) / duration);
        RECT line = {x, plotTop, x + 1, plotTop + plotHeight};
        FillRect(canvas, &line, static_cast<HBRUSH>(GetStockObject(cursorBrush)));
    }
};

Visualization visualizer;

class WaveformProvider final : public IAIMPExtensionWaveformProvider {
    LONG references = 1;
public:
    HRESULT WINAPI QueryInterface(REFIID id, void** result) override {
        return query<IAIMPExtensionWaveformProvider>(this, id, IID_IAIMPExtensionWaveformProvider, result);
    }
    ULONG WINAPI AddRef() override { return InterlockedIncrement(&references); }
    ULONG WINAPI Release() override { return InterlockedDecrement(&references); }
    HRESULT WINAPI Calculate(IAIMPString*, IAIMPTaskOwner*, PAIMPWaveformPeakInfo peaks, INT32 count) override {
        if (!spectrumActive.load()) return E_NOTIMPL;
        if (!peaks || count <= 0) return E_INVALIDARG;
        // The skin still asks for its underlying seek bar. Satisfy it without opening the audio file.
        std::fill_n(peaks, count, TAIMPWaveformPeakInfo{});
        return S_OK;
    }
};
WaveformProvider waveformProvider;

bool applyStripLayout(int factor, bool follow) {
    IAIMPServiceSkinsManager* manager = nullptr;
    if (FAILED(core->QueryInterface(IID_IAIMPServiceSkinsManager, reinterpret_cast<void**>(&manager)))) return false;
    AimpPtr<IAIMPServiceSkinsManager> skins(manager);
    IAIMPPropertyList* properties = nullptr;
    if (FAILED(skins->QueryInterface(IID_IAIMPPropertyList, reinterpret_cast<void**>(&properties)))) return false;
    AimpPtr<IAIMPPropertyList> skinProperties(properties);
    IAIMPString* current = nullptr;
    if (FAILED(skinProperties->GetValueAsObject(AIMP_SERVICE_SKINSMAN_PROPID_SKIN, IID_IAIMPString,
        reinterpret_cast<void**>(&current)))) return false;
    AimpPtr<IAIMPString> currentSkin(current);
    const bool active = currentSkin && currentSkin->GetLength() > 0 && CompareStringOrdinal(
        currentSkin->GetData(), currentSkin->GetLength(), L"SpectrogramProbe.acs6", -1, TRUE) == CSTR_EQUAL;
    std::wstring filename(32768, L'\0');
    const auto length = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), filename.data(), filename.size());
    if (!length || length == filename.size()) return false;
    filename.resize(length);
    filename.resize(filename.find_last_of(L"\\/") + 1);
    filename += L"layouts\\" + std::to_wstring(factor) + (follow ? L"\\follow" : L"") + L"\\SpectrogramProbe.acs6";
    auto layout = makeString(filename.c_str());
    if (!layout || FAILED(skins->Install(layout.get(), 0))) return false;
    if (!active) return true;
    // Beta 8 keeps the loaded layout when the same filename is reapplied.
    auto builtin = makeString(L"");
    return builtin && SUCCEEDED(skins->Select(builtin.get())) && SUCCEEDED(skins->Select(currentSkin.get()));
}

class OptionsFrame final : public IAIMPOptionsDialogFrame, public IAIMPUIChangeEvents {
    LONG references = 1;
    IAIMPUIForm* form = nullptr;
    IAIMPUIComboBox* multiplier = nullptr;
    IAIMPUIComboBox* window = nullptr;
    IAIMPUIComboBox* stripHeight = nullptr;
    IAIMPUIComboBox* channel = nullptr;
    IAIMPUIComboBox* paletteChoice = nullptr;
    IAIMPUICheckBox* followTrack = nullptr;
    IAIMPUISlider* scale = nullptr;
    AimpPtr<IUnknown> scaleIdentity;
    bool loading = false;

    bool createLabel(IAIMPServiceUI* ui, const wchar_t* caption, RECT bounds) {
        IAIMPUILabel* labelObject = nullptr;
        if (FAILED(ui->CreateControl(form, form, nullptr, nullptr, IID_IAIMPUILabel,
            reinterpret_cast<void**>(&labelObject)))) return false;
        AimpPtr<IAIMPUILabel> label(labelObject);
        auto text = makeString(caption);
        if (!text || FAILED(label->SetValueAsObject(AIMPUI_LABEL_PROPID_TEXT, text.get()))) return false;
        return SUCCEEDED(label->SetPlacement({ualNone, {}, {1, 1, 0, 0}, bounds}));
    }

    bool createScale(IAIMPServiceUI* ui) {
        if (!createLabel(ui, L"Шкала частот", {12, 136, 160, 160}) ||
            !createLabel(ui, L"Линейная", {168, 158, 246, 182}) ||
            !createLabel(ui, L"Логарифмическая", {271, 158, 403, 182}) ||
            FAILED(ui->CreateControl(form, form, nullptr, static_cast<IAIMPUIChangeEvents*>(this),
                IID_IAIMPUISlider, reinterpret_cast<void**>(&scale)))) return false;
        IUnknown* identity = nullptr;
        if (FAILED(scale->QueryInterface(iidUnknown, reinterpret_cast<void**>(&identity)))) return false;
        scaleIdentity.reset(identity);
        return SUCCEEDED(scale->SetValueAsInt32(AIMPUI_SLIDER_PROPID_AUTOSIZE, 0)) &&
            SUCCEEDED(scale->SetValueAsInt32(AIMPUI_SLIDER_PROPID_HORIZONTAL, 1)) &&
            SUCCEEDED(scale->SetValueAsInt32(AIMPUI_SLIDER_PROPID_VALUEMIN, 0)) &&
            SUCCEEDED(scale->SetValueAsInt32(AIMPUI_SLIDER_PROPID_VALUEMAX, logScaleMax)) &&
            SUCCEEDED(scale->SetValueAsInt32(AIMPUI_SLIDER_PROPID_PAGESIZE, 1)) &&
            SUCCEEDED(scale->SetValueAsInt32(AIMPUI_SLIDER_PROPID_MARKS, 1)) &&
            SUCCEEDED(scale->SetPlacement({ualNone, {}, {1, 1, 0, 0}, {168, 132, 386, 158}}));
    }

    bool createChoice(IAIMPServiceUI* ui, const wchar_t* caption, int top, IAIMPUIComboBox** control) {
        if (!createLabel(ui, caption, {12, top + 4, 160, top + 28})) return false;
        if (FAILED(ui->CreateControl(form, form, nullptr, static_cast<IAIMPUIChangeEvents*>(this),
            IID_IAIMPUIComboBox, reinterpret_cast<void**>(control)))) return false;
        return SUCCEEDED((*control)->SetPlacement({ualNone, {}, {1, 1, 0, 0}, {168, top, 350, top + 26}})) &&
            SUCCEEDED((*control)->SetValueAsInt32(AIMPUI_COMBOBOX_PROPID_STYLE, AIMPUI_COMBOBOX_STYLE_LIST));
    }

    bool populateChoices() {
        const auto addFactor = [](IAIMPUIComboBox* box, int factor) {
            wchar_t label[10];
            std::swprintf(label, std::size(label), L"×%d", factor);
            auto text = makeString(label);
            return text && SUCCEEDED(box->Add(text.get(), 0));
        };
        for (int factor : fftMultipliers) {
            if (!addFactor(multiplier, factor)) return false;
        }
        for (int factor = 1; factor <= maxHeightMultiplier; ++factor) {
            if (!addFactor(stripHeight, factor)) return false;
        }
        const auto addNames = [](IAIMPUIComboBox* box, const auto& names) {
            for (const wchar_t* name : names) {
                auto text = makeString(name);
                if (!text || FAILED(box->Add(text.get(), 0))) return false;
            }
            return true;
        };
        return addNames(channel, channelNames) && addNames(paletteChoice, paletteNames) &&
            addNames(window, windowNames);
    }

    void select(SpectrumSettings values) {
        loading = true;
        const auto index = std::find(fftMultipliers.begin(), fftMultipliers.end(), values.multiplier) -
            fftMultipliers.begin();
        multiplier->SetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, static_cast<INT32>(index));
        window->SetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, static_cast<INT32>(values.window));
        stripHeight->SetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, values.height - 1);
        followTrack->SetValueAsInt32(AIMPUI_CHECKBOX_PROPID_STATE, values.followTrack);
        scale->SetValueAsInt32(AIMPUI_SLIDER_PROPID_VALUE, values.logPercent / logPercentStep);
        channel->SetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, static_cast<INT32>(values.channel));
        paletteChoice->SetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, static_cast<INT32>(values.palette));
        loading = false;
    }

    void save() {
        INT32 factorIndex = -1, windowIndex = -1, heightIndex = -1, scaleIndex = -1;
        INT32 channelIndex = -1, paletteIndex = -1;
        if (FAILED(multiplier->GetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, &factorIndex)) ||
            FAILED(window->GetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, &windowIndex)) ||
            FAILED(stripHeight->GetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, &heightIndex)) ||
            FAILED(scale->GetValueAsInt32(AIMPUI_SLIDER_PROPID_VALUE, &scaleIndex)) ||
            FAILED(channel->GetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, &channelIndex)) ||
            FAILED(paletteChoice->GetValueAsInt32(AIMPUI_COMBOBOX_PROPID_ITEMINDEX, &paletteIndex)) ||
            paletteIndex < 0 || paletteIndex >= static_cast<int>(paletteNames.size()) ||
            channelIndex < 0 || channelIndex >= static_cast<int>(channelNames.size()) ||
            scaleIndex < 0 || scaleIndex > logScaleMax || heightIndex < 0 || heightIndex >= maxHeightMultiplier ||
            factorIndex < 0 || static_cast<size_t>(factorIndex) >= fftMultipliers.size() ||
            windowIndex < 0 || static_cast<size_t>(windowIndex) >= windowNames.size()) return;

        INT32 follow = 0;
        if (FAILED(followTrack->GetValueAsInt32(AIMPUI_CHECKBOX_PROPID_STATE, &follow))) return;
        const SpectrumSettings chosen{static_cast<UINT16>(fftMultipliers[factorIndex]), static_cast<WindowFunction>(windowIndex),
            static_cast<UINT8>(heightIndex + 1), static_cast<UINT8>(follow == AIMPUI_CHECKSTATE_CHECKED),
            static_cast<UINT8>(logPercentStep * scaleIndex), static_cast<ChannelMode>(channelIndex),
            static_cast<PaletteMode>(paletteIndex)};
        const auto previous = settings.load();
        if (chosen == previous) return;
        auto multiplierPath = makeString(multiplierKey);
        auto windowPath = makeString(windowKey);
        auto heightPath = makeString(heightKey);
        const auto followPath = makeString(followKey);
        const auto scalePath = makeString(logPercentKey);
        const auto channelPath = makeString(channelKey);
        const auto palettePath = makeString(paletteKey);
        if (!multiplierPath || !windowPath || !heightPath || !followPath || !scalePath ||
            !channelPath || !palettePath) return;
        const auto persist = [&](SpectrumSettings values) {
            return SUCCEEDED(config->SetValueAsInt32(multiplierPath.get(), values.multiplier)) &&
                SUCCEEDED(config->SetValueAsInt32(windowPath.get(), static_cast<INT32>(values.window))) &&
                SUCCEEDED(config->SetValueAsInt32(heightPath.get(), values.height)) &&
                SUCCEEDED(config->SetValueAsInt32(followPath.get(), values.followTrack)) &&
                SUCCEEDED(config->SetValueAsInt32(scalePath.get(), values.logPercent)) &&
                SUCCEEDED(config->SetValueAsInt32(channelPath.get(), static_cast<INT32>(values.channel))) &&
                SUCCEEDED(config->SetValueAsInt32(palettePath.get(), static_cast<INT32>(values.palette))) &&
                SUCCEEDED(config->FlushCache());
        };
        const bool resize = chosen.height != previous.height || chosen.followTrack != previous.followTrack;
        switchingLayout.store(resize);
        const bool saved = persist(chosen) && (!resize || applyStripLayout(chosen.height, chosen.followTrack));
        if (saved) {
            settings.store(chosen);
            if (chosen.followTrack != previous.followTrack) libraryTrackFocus.setEnabled(chosen.followTrack);
        }
        switchingLayout.store(false);
        if (!saved) {
            persist(previous);
            if (form) {
                select(previous);
                MessageBoxW(form->GetHandle(), L"Не удалось сохранить настройки спектрограммы или применить обложку.",
                    L"Спектрограмма", MB_OK | MB_ICONERROR);
            }
        }
    }

public:
    HRESULT WINAPI QueryInterface(REFIID id, void** result) override {
        if (IsEqualGUID(id, IID_IAIMPUIChangeEvents)) {
            return query<IAIMPUIChangeEvents>(this, id, IID_IAIMPUIChangeEvents, result);
        }
        return query<IAIMPOptionsDialogFrame>(this, id, IID_IAIMPOptionsDialogFrame, result);
    }
    ULONG WINAPI AddRef() override { return InterlockedIncrement(&references); }
    ULONG WINAPI Release() override { return InterlockedDecrement(&references); }

    HRESULT WINAPI GetName(IAIMPString** name) override {
        if (!name) return E_POINTER;
        *name = makeString(L"Спектрограмма").release();
        return *name ? S_OK : E_FAIL;
    }

    HWND WINAPI CreateFrame(HWND parent) override {
        IAIMPServiceUI* service = nullptr;
        if (FAILED(core->QueryInterface(IID_IAIMPServiceUI, reinterpret_cast<void**>(&service)))) return nullptr;
        AimpPtr<IAIMPServiceUI> ui(service);
        auto name = makeString(L"StaticSpectrogramOptions");
        if (!name || FAILED(ui->CreateForm(parent, AIMPUI_SERVICE_CREATEFORM_FLAGS_CHILD,
            name.get(), nullptr, &form))) return nullptr;
        loading = true;
        form->SetValueAsInt32(AIMPUI_FORM_PROPID_BORDERSTYLE, AIMPUI_FLAGS_BORDERSTYLE_NONE);
        if (!createChoice(ui.get(), L"Множитель FFT", 12, &multiplier) ||
            !createChoice(ui.get(), L"Оконная функция", 52, &window) ||
            !createChoice(ui.get(), L"Высота полосы", 92, &stripHeight) || !createScale(ui.get()) ||
            !createChoice(ui.get(), L"Каналы", 182, &channel) ||
            !createChoice(ui.get(), L"Палитра", 222, &paletteChoice) || !populateChoices()) {
            DestroyFrame();
            return nullptr;
        }
        auto caption = makeString(L"Выделять играющий трек в фонотеке");
        if (!caption || FAILED(ui->CreateControl(form, form, nullptr, static_cast<IAIMPUIChangeEvents*>(this),
            IID_IAIMPUICheckBox, reinterpret_cast<void**>(&followTrack))) ||
            FAILED(followTrack->SetValueAsObject(AIMPUI_CHECKBOX_PROPID_CAPTION, caption.get())) ||
            FAILED(followTrack->SetPlacement({ualNone, {}, {1, 1, 0, 0}, {12, 262, 380, 288}}))) {
            DestroyFrame();
            return nullptr;
        }
        select(settings.load());
        return form->GetHandle();
    }

    void WINAPI DestroyFrame() override {
        loading = true;
        if (multiplier) std::exchange(multiplier, nullptr)->Release();
        if (window) std::exchange(window, nullptr)->Release();
        if (stripHeight) std::exchange(stripHeight, nullptr)->Release();
        if (channel) std::exchange(channel, nullptr)->Release();
        if (paletteChoice) std::exchange(paletteChoice, nullptr)->Release();
        if (followTrack) std::exchange(followTrack, nullptr)->Release();
        scaleIdentity.reset();
        if (scale) std::exchange(scale, nullptr)->Release();
        if (form) {
            AimpPtr<IAIMPUIForm> oldForm(std::exchange(form, nullptr));
            oldForm->Destroy(FALSE);
        }
        loading = false;
    }

    void WINAPI Notification(INT32 id) override {
        if (!multiplier || !window || !stripHeight || !channel || !paletteChoice || !followTrack || !scale) return;
        if (id == AIMP_SERVICE_OPTIONSDIALOG_NOTIFICATION_LOAD) select(settings.load());
        if (id == AIMP_SERVICE_OPTIONSDIALOG_NOTIFICATION_SAVE) save();
        if (id == AIMP_SERVICE_OPTIONSDIALOG_NOTIFICATION_RESET) {
            select(defaultSettings);
            OnChanged(nullptr);
        }
    }

    void WINAPI OnChanged(IUnknown* sender) override {
        if (loading || !optionsDialog || !multiplier || !window || !stripHeight || !channel ||
            !paletteChoice || !followTrack || !scale) return;
        // AIMP's slider tracks a fractional position even when the SDK exposes an integer.
        INT32 index = 0;
        if (sender && sender == scaleIdentity.get() &&
            SUCCEEDED(scale->GetValueAsInt32(AIMPUI_SLIDER_PROPID_VALUE, &index))) {
            loading = true;
            scale->SetValueAsInt32(AIMPUI_SLIDER_PROPID_VALUE, std::clamp(index, 0, logScaleMax));
            loading = false;
        }
        optionsDialog->FrameModified(this);
    }
};

OptionsFrame optionsFrame;

class Plugin final : public IAIMPPlugin, public IAIMPExternalSettingsDialog {
    LONG references = 1;
    void releaseServices() {
        if (uiMode) std::exchange(uiMode, nullptr)->Release();
        skinSettingsPath.clear();
        if (optionsDialog) std::exchange(optionsDialog, nullptr)->Release();
        if (config) std::exchange(config, nullptr)->Release();
        if (fileInfo) std::exchange(fileInfo, nullptr)->Release();
        if (decoders) std::exchange(decoders, nullptr)->Release();
        if (player) std::exchange(player, nullptr)->Release();
        core = nullptr;
    }
    bool optionsRegistered = false;
    bool waveformRegistered = false;

public:
    HRESULT WINAPI QueryInterface(REFIID id, void** result) override {
        if (IsEqualGUID(id, IID_IAIMPExternalSettingsDialog)) {
            return query<IAIMPExternalSettingsDialog>(this, id, IID_IAIMPExternalSettingsDialog, result);
        }
        return query<IAIMPPlugin>(this, id, iidUnknown, result);
    }
    ULONG WINAPI AddRef() override { return InterlockedIncrement(&references); }
    ULONG WINAPI Release() override { return InterlockedDecrement(&references); }
    PChar WINAPI InfoGet(INT32 field) override {
        static wchar_t name[] = L"Static spectrogram probe";
        static wchar_t author[] = L"HellbringerOnline";
        static wchar_t description[] = L"Better AIMP 0.2.1";
        static wchar_t empty[] = L"";
        if (field == AIMP_PLUGIN_INFO_NAME) return name;
        if (field == AIMP_PLUGIN_INFO_AUTHOR) return author;
        if (field == AIMP_PLUGIN_INFO_SHORT_DESCRIPTION) return description;
        return empty;
    }
    DWORD WINAPI InfoGetCategories() override { return AIMP_PLUGIN_CATEGORY_VISUALS; }
    void WINAPI Show(HWND) override {
        if (optionsRegistered) optionsDialog->FrameShow(static_cast<IAIMPOptionsDialogFrame*>(&optionsFrame), TRUE);
    }
    HRESULT WINAPI Initialize(IAIMPCore* host) override {
        core = host;
        HRESULT result = host->QueryInterface(IID_IAIMPServicePlayer, reinterpret_cast<void**>(&player));
        if (SUCCEEDED(result))
            result = host->QueryInterface(IID_IAIMPServiceAudioDecoders, reinterpret_cast<void**>(&decoders));
        if (SUCCEEDED(result))
            result = host->QueryInterface(IID_IAIMPServiceFileInfo, reinterpret_cast<void**>(&fileInfo));
        if (FAILED(result)) {
            releaseServices();
            return result;
        }
        host->QueryInterface(IID_IAIMPServiceConfig, reinterpret_cast<void**>(&config));
        IAIMPServiceUI* rawUI = nullptr;
        if (SUCCEEDED(host->QueryInterface(IID_IAIMPServiceUI, reinterpret_cast<void**>(&rawUI))) && rawUI) {
            AimpPtr<IAIMPServiceUI> ui(rawUI);
            ui->QueryInterface(IID_IAIMPUIMode, reinterpret_cast<void**>(&uiMode));
        }
        IAIMPString* rawSkinPath = nullptr;
        if (SUCCEEDED(host->GetPath(AIMP_CORE_PATH_SKINS, &rawSkinPath)) && rawSkinPath) {
            AimpPtr<IAIMPString> skinPath(rawSkinPath);
            skinSettingsPath.assign(skinPath->GetData(), skinPath->GetLength());
            if (!skinSettingsPath.empty() && skinSettingsPath.back() != L'\\')
                skinSettingsPath += L'\\';
            skinSettingsPath += L"SpectrogramProbe.ini";
        }
        settings.store(loadSettings());
        result = host->RegisterExtension(IID_IAIMPServiceVisualizations, &visualizer);
        if (SUCCEEDED(result)) {
            libraryTrackFocus.setEnabled(settings.load().followTrack);
            waveformRegistered = SUCCEEDED(host->RegisterExtension(IID_IAIMPServiceWaveform, &waveformProvider));
            if (config && SUCCEEDED(host->QueryInterface(IID_IAIMPServiceOptionsDialog,
                reinterpret_cast<void**>(&optionsDialog)))) {
                optionsRegistered = SUCCEEDED(host->RegisterExtension(IID_IAIMPServiceOptionsDialog,
                    static_cast<IAIMPOptionsDialogFrame*>(&optionsFrame)));
            }
        }
        if (FAILED(result)) releaseServices();
        return result;
    }
    HRESULT WINAPI Finalize() override {
        libraryTrackFocus.setEnabled(false);
        if (waveformRegistered) core->UnregisterExtension(&waveformProvider);
        waveformRegistered = false;
        if (optionsRegistered) core->UnregisterExtension(static_cast<IAIMPOptionsDialogFrame*>(&optionsFrame));
        optionsFrame.DestroyFrame();
        optionsRegistered = false;
        if (core) core->UnregisterExtension(&visualizer);
        releaseServices();
        return S_OK;
    }
    void WINAPI SystemNotification(INT32, IUnknown*) override {}
};
Plugin plugin;
}

extern "C" EXPORT HRESULT WINAPI AIMPPluginGetHeader(IAIMPPlugin** header) {
    if (!header) return E_POINTER;
    *header = &plugin;
    plugin.AddRef();
    return S_OK;
}
