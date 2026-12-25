#include "SlotModel.h"

#include <ShlObj.h>
#include <ShObjIdl.h>
#include <Shellapi.h>
#include <d2d1_1.h>
#include <winhttp.h>
#include <TlHelp32.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "../shared/IconScaleMath.h"
#include "../shared/SearchMatch.h"
#include "../shared/StandaloneCompat.h"
#include "AppIndex.h"

namespace winrings
{
    namespace
    {
        std::wstring FileStemOfPath(const std::wstring& path)
        {
            const size_t slash = path.find_last_of(L"\\/");
            std::wstring name = (slash != std::wstring::npos) ? path.substr(slash + 1) : path;
            const size_t dot = name.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0)
                name.resize(dot);
            return name;
        }

        std::wstring ParentFolderNameOf(const std::wstring& path)
        {
            const size_t slash = path.find_last_of(L"\\/");
            if (slash == std::wstring::npos || slash == 0)
                return {};
            const size_t prevSlash = path.find_last_of(L"\\/", slash - 1);
            if (prevSlash == std::wstring::npos)
                return {};
            std::wstring folder = path.substr(prevSlash + 1, slash - prevSlash - 1);
            if (_wcsicmp(folder.c_str(), L"Application") == 0 ||
                _wcsicmp(folder.c_str(), L"bin") == 0 ||
                _wcsicmp(folder.c_str(), L"x64") == 0 ||
                _wcsicmp(folder.c_str(), L"win64") == 0 ||
                _wcsicmp(folder.c_str(), L"Program Files") == 0 ||
                _wcsicmp(folder.c_str(), L"Program Files (x86)") == 0 ||
                _wcsicmp(folder.c_str(), L"System32") == 0 ||
                _wcsicmp(folder.c_str(), L"Windows") == 0)
            {
                return ParentFolderNameOf(path.substr(0, slash));
            }
            return folder;
        }

        void AddAliasUnique(std::vector<std::wstring>& aliases, const std::wstring& value)
        {
            const std::wstring t = TrimCopyW(value);
            if (t.empty())
                return;
            const std::wstring low = ToLowerFold(t);
            for (const auto& existing : aliases)
            {
                if (ToLowerFold(existing) == low)
                    return;
            }
            aliases.push_back(t);
        }

        bool EndsWithInsensitiveW(const std::wstring& s, const wchar_t* suffix) noexcept;

        bool IsCurrentProcessElevated() noexcept
        {
            HANDLE token = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) || !token)
                return false;
            TOKEN_ELEVATION elev{};
            DWORD retLen = 0;
            const BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &retLen);
            CloseHandle(token);
            return ok && elev.TokenIsElevated != 0;
        }

        bool DuplicateMediumPrimaryToken(HANDLE& outPrimaryToken) noexcept
        {
            outPrimaryToken = nullptr;

            // Borrow the Medium-IL session shell token (sihost.exe first, explorer.exe fallback).
            // Never use TokenLinkedToken: without SeTcbPrivilege it returns SecurityIdentification
            // (ERROR_BAD_IMPERSONATION_LEVEL 1346) on DuplicateTokenEx(..., TokenPrimary).
            DWORD mySession = 0;
            if (!ProcessIdToSessionId(GetCurrentProcessId(), &mySession))
                return false;

            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap == INVALID_HANDLE_VALUE)
                return false;

            struct TokenDonor
            {
                int rank;
                DWORD pid;
            };
            std::vector<TokenDonor> donors;
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe))
            {
                do
                {
                    int rank = -1;
                    if (_wcsicmp(pe.szExeFile, L"sihost.exe") == 0)
                        rank = 0;
                    else if (_wcsicmp(pe.szExeFile, L"explorer.exe") == 0)
                        rank = 1;
                    if (rank < 0)
                        continue;

                    DWORD donorSession = 0;
                    if (ProcessIdToSessionId(pe.th32ProcessID, &donorSession) && donorSession == mySession)
                        donors.push_back(TokenDonor{ rank, pe.th32ProcessID });
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);

            std::sort(donors.begin(), donors.end(), [](const TokenDonor& a, const TokenDonor& b) noexcept {
                return a.rank < b.rank;
            });

            for (const auto& donor : donors)
            {
                HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, donor.pid);
                if (!proc)
                    continue;
                HANDLE donorToken = nullptr;
                const BOOL gotToken = OpenProcessToken(
                    proc, TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &donorToken);
                CloseHandle(proc);
                if (!gotToken || !donorToken)
                    continue;
                const BOOL dupOk = DuplicateTokenEx(
                    donorToken, MAXIMUM_ALLOWED, nullptr,
                    SecurityImpersonation, TokenPrimary, &outPrimaryToken);
                CloseHandle(donorToken);
                if (dupOk && outPrimaryToken)
                    return true;
                outPrimaryToken = nullptr;
            }
            return false;
        }

        bool IsValidDirectoryPath(const std::wstring& path) noexcept
        {
            if (path.empty())
                return false;
            const DWORD attrs = GetFileAttributesW(path.c_str());
            return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        }

        std::wstring ParentDirectoryOfPath(const std::wstring& path)
        {
            const size_t slash = path.find_last_of(L"\\/");
            if (slash == std::wstring::npos || slash == 0)
                return {};
            if (slash == 2 && path.size() >= 3 && path[1] == L':')
                return path.substr(0, 3);
            return path.substr(0, slash);
        }

        bool LaunchDeElevatedExecutable(
            const std::wstring& exePath,
            const std::wstring& arguments,
            const std::wstring& explicitWorkDir)
        {
            HANDLE hPrimary = nullptr;
            if (!DuplicateMediumPrimaryToken(hPrimary) || !hPrimary)
                return false;

            std::wstring cmdLine = BuildDeElevatedCommandLine(exePath, arguments);
            std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
            cmdBuf.push_back(L'\0');

            std::wstring chosenWorkDir;
            if (IsValidDirectoryPath(explicitWorkDir))
            {
                chosenWorkDir = explicitWorkDir;
            }
            else
            {
                std::wstring parentDir = ParentDirectoryOfPath(exePath);
                if (IsValidDirectoryPath(parentDir))
                    chosenWorkDir = std::move(parentDir);
            }
            const wchar_t* workDirPtr = chosenWorkDir.empty() ? nullptr : chosenWorkDir.c_str();

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            const BOOL ok = CreateProcessWithTokenW(
                hPrimary, 0, exePath.c_str(), cmdBuf.data(),
                CREATE_UNICODE_ENVIRONMENT, nullptr, workDirPtr, &si, &pi);
            CloseHandle(hPrimary);
            if (!ok)
                return false;

            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
        }

        bool LaunchDeElevatedViaShellHandler(const std::wstring& targetPathOrUrl)
        {
            const std::wstring rundll32 = SlotModel::ExpandEnv(L"%SystemRoot%\\System32\\rundll32.exe");
            if (rundll32.empty())
                return false;
            return LaunchDeElevatedExecutable(
                rundll32, L"url.dll,FileProtocolHandler " + targetPathOrUrl, L"");
        }

        bool EndsWithInsensitiveW(const std::wstring& s, const wchar_t* suffix) noexcept
        {
            const size_t slen = wcslen(suffix);
            if (s.size() < slen)
                return false;
            return _wcsicmp(s.c_str() + (s.size() - slen), suffix) == 0;
        }

        bool ResolveKnownFolderAumidPath(const std::wstring& aumid, std::wstring& outPath)
        {
            outPath.clear();
            if (aumid.size() >= 38 && aumid[0] == L'{')
            {
                const size_t closeBrace = aumid.find(L'}');
                if (closeBrace != std::wstring::npos && closeBrace < 64)
                {
                    const std::wstring guidText = aumid.substr(0, closeBrace + 1);
                    KNOWNFOLDERID folderId{};
                    if (SUCCEEDED(CLSIDFromString(guidText.c_str(), &folderId)))
                    {
                        PWSTR folderPath = nullptr;
                        if (SUCCEEDED(SHGetKnownFolderPath(folderId, 0, nullptr, &folderPath)) && folderPath)
                        {
                            std::wstring rel = aumid.substr(closeBrace + 1);
                            if (!rel.empty() && (rel[0] == L'\\' || rel[0] == L'/'))
                                rel.erase(rel.begin());
                            std::wstring candidate = folderPath;
                            CoTaskMemFree(folderPath);
                            if (!rel.empty())
                            {
                                if (!candidate.empty() && candidate.back() != L'\\' && candidate.back() != L'/')
                                    candidate.push_back(L'\\');
                                candidate += rel;
                            }
                            if (!candidate.empty() && GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
                            {
                                outPath = std::move(candidate);
                                return true;
                            }
                        }
                    }
                }
            }
            if (aumid.size() >= 2 && aumid[1] == L':' && GetFileAttributesW(aumid.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                outPath = aumid;
                return true;
            }
            return false;
        }

        bool ResolveAppxPackageInstallDir(const std::wstring& aumid, std::wstring& outDir)
        {
            outDir.clear();
            const size_t bang = aumid.find(L'!');
            if (bang == std::wstring::npos || bang == 0)
                return false;
            const std::wstring familyName = aumid.substr(0, bang);

            using GetPackagesByPackageFamilyFn = LONG(WINAPI*)(PCWSTR, UINT32*, PWSTR*, UINT32*, WCHAR*);
            using GetPackagePathByFullNameFn = LONG(WINAPI*)(PCWSTR, UINT32*, PWSTR);

            auto findProc = [](const char* name) -> FARPROC {
                if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll"))
                {
                    if (FARPROC fn = GetProcAddress(k32, name))
                        return fn;
                }
                HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
                return kb ? GetProcAddress(kb, name) : nullptr;
            };

            auto getPkgs = reinterpret_cast<GetPackagesByPackageFamilyFn>(findProc("GetPackagesByPackageFamily"));
            auto getPkgPath = reinterpret_cast<GetPackagePathByFullNameFn>(findProc("GetPackagePathByFullName"));
            if (!getPkgs || !getPkgPath)
                return false;

            UINT32 count = 0;
            UINT32 bufLen = 0;
            if (getPkgs(familyName.c_str(), &count, nullptr, &bufLen, nullptr) != ERROR_INSUFFICIENT_BUFFER ||
                count == 0 || bufLen == 0)
            {
                return false;
            }

            std::vector<PWSTR> fullNames(count, nullptr);
            std::vector<wchar_t> buf(bufLen, L'\0');
            if (getPkgs(familyName.c_str(), &count, fullNames.data(), &bufLen, buf.data()) != ERROR_SUCCESS ||
                count == 0 || !fullNames[0])
            {
                return false;
            }

            UINT32 pathLen = 0;
            if (getPkgPath(fullNames[0], &pathLen, nullptr) != ERROR_INSUFFICIENT_BUFFER || pathLen == 0)
                return false;

            std::vector<wchar_t> pathBuf(pathLen + 1, L'\0');
            if (getPkgPath(fullNames[0], &pathLen, pathBuf.data()) != ERROR_SUCCESS || !pathBuf[0])
                return false;

            outDir = pathBuf.data();
            return !outDir.empty();
        }

        void PopulateSearchAliases(RingSlot& slot, const std::wstring& configuredLabel,
            const std::wstring& exePath, const AppIndex* appIndex)
        {
            AddAliasUnique(slot.searchAliases, slot.label);
            AddAliasUnique(slot.searchAliases, configuredLabel);
            if (!exePath.empty())
            {
                const std::wstring stem = FileStemOfPath(exePath);
                AddAliasUnique(slot.searchAliases, stem);
                AddAliasUnique(slot.searchAliases, AppIndex::ResolveExecutableFriendlyName(exePath));
                if (appIndex)
                    AddAliasUnique(slot.searchAliases, appIndex->FindFriendlyNameForExe(exePath));
                const std::wstring parent = ParentFolderNameOf(exePath);
                if (!parent.empty() && parent.size() <= 40)
                    AddAliasUnique(slot.secondarySearchAliases, parent);
            }
            for (const auto& w : slot.windows)
                AddAliasUnique(slot.secondarySearchAliases, w.title);
            for (const auto& sub : slot.subItems)
                AddAliasUnique(slot.secondarySearchAliases, sub.label);
        }

        std::wstring InferLabel(SlotKind kind, const std::wstring& pathOrUrl)
        {
            if (kind == SlotKind::RecycleBin)
                return L"Recycle Bin";
            if (kind == SlotKind::Website)
            {
                URL_COMPONENTS uc{ sizeof(uc) };
                wchar_t host[256]{};
                uc.lpszHostName = host;
                uc.dwHostNameLength = _countof(host);
                if (WinHttpCrackUrl(pathOrUrl.c_str(), static_cast<DWORD>(pathOrUrl.size()), 0, &uc) && host[0])
                    return host;
                return pathOrUrl;
            }
            const size_t slash = pathOrUrl.find_last_of(L"\\/");
            std::wstring name = (slash != std::wstring::npos) ? pathOrUrl.substr(slash + 1) : pathOrUrl;
            if (name.empty())
                return pathOrUrl;
            const size_t dot = name.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0 && kind != SlotKind::Folder)
                name.resize(dot);
            return name;
        }

        bool IsRecycleBinFull()
        {
            SHQUERYRBINFO info{ sizeof(info) };
            if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &info)))
                return info.i64NumItems > 0;
            return false;
        }

        Microsoft::WRL::ComPtr<IWICBitmapSource> LoadImageFromFileWic(
            IWICImagingFactory* wic, const std::wstring& path)
        {
            if (!wic || path.empty())
                return nullptr;
            Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
            if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf())) || !decoder)
                return nullptr;
            UINT frameCount = 0;
            if (FAILED(decoder->GetFrameCount(&frameCount)) || frameCount == 0)
                return nullptr;

            uint32_t bestFrameIdx = 0;
            if (frameCount > 1)
            {
                std::vector<std::pair<uint32_t, uint32_t>> sizes;
                sizes.reserve(frameCount);
                for (UINT i = 0; i < frameCount; ++i)
                {
                    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> probe;
                    UINT fw = 0, fh = 0;
                    if (SUCCEEDED(decoder->GetFrame(i, probe.GetAddressOf())) && probe &&
                        SUCCEEDED(probe->GetSize(&fw, &fh)))
                    {
                        sizes.emplace_back(fw, fh);
                    }
                    else
                    {
                        sizes.emplace_back(0u, 0u);
                    }
                }
                bestFrameIdx = SelectBestIconFrameIndex(sizes);
            }

            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            if (FAILED(decoder->GetFrame(bestFrameIdx, frame.GetAddressOf())) || !frame)
                return nullptr;
            Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
            if (FAILED(wic->CreateFormatConverter(converter.GetAddressOf())) || !converter)
                return nullptr;
            if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
                return nullptr;
            return converter;
        }

        Microsoft::WRL::ComPtr<ID2D1Factory> GetSharedWicD2DFactory()
        {
            static std::mutex s_facMutex;
            static Microsoft::WRL::ComPtr<ID2D1Factory> s_factory;
            std::lock_guard<std::mutex> lock(s_facMutex);
            if (!s_factory)
                D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, s_factory.GetAddressOf());
            return s_factory;
        }

        Microsoft::WRL::ComPtr<IWICBitmapSource> RenderBuiltinIconWic(
            IWICImagingFactory* wic, const std::wstring& spec)
        {
            if (!wic || spec.rfind(L"builtin:", 0) != 0)
                return nullptr;

            static std::mutex s_builtinMutex;
            static std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<IWICBitmapSource>> s_builtinCache;
            {
                std::lock_guard<std::mutex> lock(s_builtinMutex);
                if (auto it = s_builtinCache.find(spec); it != s_builtinCache.end())
                    return it->second;
            }

            Microsoft::WRL::ComPtr<ID2D1Factory> factory = GetSharedWicD2DFactory();
            if (!factory)
                return nullptr;

            Microsoft::WRL::ComPtr<IWICBitmap> bmp;
            if (FAILED(wic->CreateBitmap(128, 128, GUID_WICPixelFormat32bppPBGRA,
                WICBitmapCacheOnDemand, bmp.GetAddressOf())) || !bmp)
                return nullptr;

            const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
            if (FAILED(factory->CreateWicBitmapRenderTarget(bmp.Get(), props, rt.GetAddressOf())) || !rt)
                return nullptr;

            auto mk = [&](D2D1_COLOR_F c) {
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
                rt->CreateSolidColorBrush(c, br.GetAddressOf());
                return br;
            };
            auto hex = [](uint32_t rgb, float a = 1.0f) {
                return D2D1::ColorF(((rgb >> 16) & 0xFFu) / 255.0f,
                    ((rgb >> 8) & 0xFFu) / 255.0f, (rgb & 0xFFu) / 255.0f, a);
            };

            rt->BeginDraw();
            rt->SetTransform(D2D1::Matrix3x2F::Scale(2.0f, 2.0f));
            rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));

            const std::wstring name = spec.substr(8);
            if (name == L"windows")
            {
                auto b1 = mk(hex(0x38BDF8));
                auto b2 = mk(hex(0x0284C7));
                if (b1 && b2)
                {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(10, 10, 30, 30), 2.5f, 2.5f), b1.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(34, 10, 54, 30), 2.5f, 2.5f), b1.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(10, 34, 30, 54), 2.5f, 2.5f), b2.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(34, 34, 54, 54), 2.5f, 2.5f), b2.Get());
                }
            }
            else if (name == L"power" || name == L"shutdown")
            {
                const D2D1_COLOR_F col = (name == L"shutdown") ? hex(0xF87171) : hex(0xE2E8F0);
                if (auto br = mk(col))
                {
                    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> ss;
                    D2D1_STROKE_STYLE_PROPERTIES sp{};
                    sp.startCap = D2D1_CAP_STYLE_ROUND;
                    sp.endCap = D2D1_CAP_STYLE_ROUND;
                    factory->CreateStrokeStyle(sp, nullptr, 0, ss.GetAddressOf());

                    Microsoft::WRL::ComPtr<ID2D1PathGeometry> pg;
                    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(factory->CreatePathGeometry(pg.GetAddressOf())) &&
                        SUCCEEDED(pg->Open(sink.GetAddressOf())))
                    {
                        const float cx = 32.0f, cy = 34.0f, r = 17.5f;
                        const float startRad = -0.95f;
                        const float endRad = 3.14159265f * 2.0f - 2.19f;
                        const D2D1_POINT_2F p0{ cx + r * std::cos(startRad), cy + r * std::sin(startRad) };
                        const D2D1_POINT_2F p1{ cx + r * std::cos(endRad), cy + r * std::sin(endRad) };
                        sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
                        sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(r, r), 0.0f,
                            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
                        sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        sink->Close();
                        rt->DrawGeometry(pg.Get(), br.Get(), 5.0f, ss.Get());
                    }
                    rt->DrawLine(D2D1::Point2F(32, 10), D2D1::Point2F(32, 29), br.Get(), 5.0f, ss.Get());
                }
            }
            else if (name == L"restart")
            {
                if (auto br = mk(hex(0x34D399)))
                {
                    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> ss;
                    D2D1_STROKE_STYLE_PROPERTIES sp{};
                    sp.startCap = D2D1_CAP_STYLE_ROUND;
                    sp.endCap = D2D1_CAP_STYLE_ROUND;
                    factory->CreateStrokeStyle(sp, nullptr, 0, ss.GetAddressOf());

                    Microsoft::WRL::ComPtr<ID2D1PathGeometry> pg;
                    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(factory->CreatePathGeometry(pg.GetAddressOf())) &&
                        SUCCEEDED(pg->Open(sink.GetAddressOf())))
                    {
                        sink->BeginFigure(D2D1::Point2F(46, 22), D2D1_FIGURE_BEGIN_HOLLOW);
                        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(18, 22), D2D1::SizeF(18, 18), 0.0f,
                            D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(47, 42), D2D1::SizeF(18, 18), 0.0f,
                            D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
                        sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        sink->Close();
                        rt->DrawGeometry(pg.Get(), br.Get(), 4.8f, ss.Get());
                    }
                    rt->DrawLine(D2D1::Point2F(48, 13), D2D1::Point2F(48, 24), br.Get(), 4.6f, ss.Get());
                    rt->DrawLine(D2D1::Point2F(37, 24), D2D1::Point2F(48, 24), br.Get(), 4.6f, ss.Get());
                }
            }
            else if (name == L"switch-user")
            {
                if (auto br = mk(hex(0x38BDF8)))
                {
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(26, 22), 8.5f, 8.5f), br.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(12, 35, 40, 52), 8.5f, 8.5f), br.Get());
                    rt->DrawLine(D2D1::Point2F(41, 24), D2D1::Point2F(54, 24), br.Get(), 3.6f);
                    rt->DrawLine(D2D1::Point2F(49, 18), D2D1::Point2F(55, 24), br.Get(), 3.6f);
                    rt->DrawLine(D2D1::Point2F(49, 30), D2D1::Point2F(55, 24), br.Get(), 3.6f);
                    rt->DrawLine(D2D1::Point2F(41, 40), D2D1::Point2F(54, 40), br.Get(), 3.6f);
                    rt->DrawLine(D2D1::Point2F(46, 34), D2D1::Point2F(40, 40), br.Get(), 3.6f);
                    rt->DrawLine(D2D1::Point2F(46, 46), D2D1::Point2F(40, 40), br.Get(), 3.6f);
                }
            }
            else if (name == L"settings")
            {
                auto metal = mk(hex(0x94A3B8));
                auto core = mk(hex(0x38BDF8));
                auto hole = mk(hex(0x1E293B));
                if (metal && core && hole)
                {
                    for (int t = 0; t < 8; ++t)
                    {
                        const float ang = t * 45.0f;
                        rt->SetTransform(D2D1::Matrix3x2F::Rotation(ang, D2D1::Point2F(32, 32)));
                        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(28, 8, 36, 56), 2.5f, 2.5f), metal.Get());
                    }
                    rt->SetTransform(D2D1::Matrix3x2F::Identity());
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(32, 32), 18.0f, 18.0f), metal.Get());
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(32, 32), 10.0f, 10.0f), hole.Get());
                    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(32, 32), 10.0f, 10.0f), core.Get(), 2.2f);
                }
            }
            else if (name == L"apps")
            {
                auto a1 = mk(hex(0xCBD5E1));
                auto a2 = mk(hex(0x38BDF8));
                if (a1 && a2)
                {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(12, 12, 29, 29), 4.0f, 4.0f), a1.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(35, 12, 52, 29), 4.0f, 4.0f), a2.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(12, 35, 29, 52), 4.0f, 4.0f), a1.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(35, 35, 52, 52), 4.0f, 4.0f), a1.Get());
                }
            }
            else if (name == L"power-opts")
            {
                if (auto br = mk(hex(0xFBBF24)))
                {
                    Microsoft::WRL::ComPtr<ID2D1PathGeometry> pg;
                    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(factory->CreatePathGeometry(pg.GetAddressOf())) &&
                        SUCCEEDED(pg->Open(sink.GetAddressOf())))
                    {
                        sink->BeginFigure(D2D1::Point2F(36, 9), D2D1_FIGURE_BEGIN_FILLED);
                        sink->AddLine(D2D1::Point2F(17, 35));
                        sink->AddLine(D2D1::Point2F(30, 35));
                        sink->AddLine(D2D1::Point2F(26, 55));
                        sink->AddLine(D2D1::Point2F(47, 29));
                        sink->AddLine(D2D1::Point2F(34, 29));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();
                        rt->FillGeometry(pg.Get(), br.Get());
                    }
                }
            }
            else if (name == L"system")
            {
                auto frame = mk(hex(0x60A5FA));
                auto screen = mk(hex(0x1E3A5F));
                if (frame && screen)
                {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(9, 13, 55, 43), 4.0f, 4.0f), frame.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(13, 17, 51, 39), 2.0f, 2.0f), screen.Get());
                    rt->FillRectangle(D2D1::RectF(27, 43, 37, 50), frame.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(20, 49, 44, 53), 2.0f, 2.0f), frame.Get());
                }
            }
            else if (name == L"run")
            {
                auto box = mk(hex(0x1E293B));
                auto rim = mk(hex(0x38BDF8));
                if (box && rim)
                {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(10, 14, 54, 50), 6.0f, 6.0f), box.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(10, 14, 54, 50), 6.0f, 6.0f), rim.Get(), 3.0f);
                    rt->DrawLine(D2D1::Point2F(18, 25), D2D1::Point2F(28, 32), rim.Get(), 3.6f);
                    rt->DrawLine(D2D1::Point2F(18, 39), D2D1::Point2F(28, 32), rim.Get(), 3.6f);
                    rt->DrawLine(D2D1::Point2F(32, 39), D2D1::Point2F(45, 39), rim.Get(), 3.6f);
                }
            }

            if (FAILED(rt->EndDraw()))
                return nullptr;

            {
                std::lock_guard<std::mutex> lock(s_builtinMutex);
                if (s_builtinCache.size() > 64)
                    s_builtinCache.clear();
                s_builtinCache.emplace(spec, bmp);
            }
            return bmp;
        }

        Microsoft::WRL::ComPtr<IWICBitmapSource> OverlayAdminShieldBadge(
            IWICImagingFactory* wic, IWICBitmapSource* baseIcon)
        {
            if (!wic || !baseIcon)
                return baseIcon;

            static std::mutex s_badgeMutex;
            static std::unordered_map<IWICBitmapSource*, Microsoft::WRL::ComPtr<IWICBitmapSource>> s_badgeCache;
            {
                std::lock_guard<std::mutex> lock(s_badgeMutex);
                if (auto it = s_badgeCache.find(baseIcon); it != s_badgeCache.end())
                    return it->second;
            }

            Microsoft::WRL::ComPtr<ID2D1Factory> factory = GetSharedWicD2DFactory();
            if (!factory)
                return baseIcon;

            Microsoft::WRL::ComPtr<IWICBitmap> bmp;
            if (FAILED(wic->CreateBitmap(128, 128, GUID_WICPixelFormat32bppPBGRA,
                WICBitmapCacheOnDemand, bmp.GetAddressOf())) || !bmp)
                return baseIcon;

            const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
            if (FAILED(factory->CreateWicBitmapRenderTarget(bmp.Get(), props, rt.GetAddressOf())) || !rt)
                return baseIcon;

            Microsoft::WRL::ComPtr<IWICBitmapSource> scaledBase = baseIcon;
            UINT bw = 0, bh = 0;
            if (SUCCEEDED(baseIcon->GetSize(&bw, &bh)) && (bw != 128u || bh != 128u))
            {
                Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
                if (SUCCEEDED(wic->CreateBitmapScaler(scaler.GetAddressOf())) && scaler &&
                    SUCCEEDED(scaler->Initialize(baseIcon, 128u, 128u, WICBitmapInterpolationModeHighQualityCubic)))
                {
                    scaledBase = scaler;
                }
            }

            Microsoft::WRL::ComPtr<ID2D1Bitmap> d2dBase;
            rt->CreateBitmapFromWicBitmap(scaledBase.Get(), d2dBase.GetAddressOf());
            if (!d2dBase)
                return baseIcon;

            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> borderBr, blueBr, goldBr;
            rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.95f), borderBr.GetAddressOf());
            rt->CreateSolidColorBrush(D2D1::ColorF(0.14f, 0.45f, 0.92f, 1.0f), blueBr.GetAddressOf());
            rt->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.75f, 0.14f, 1.0f), goldBr.GetAddressOf());

            rt->BeginDraw();
            rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));
            rt->DrawBitmap(d2dBase.Get(), D2D1::RectF(0, 0, 128, 128));
            rt->SetTransform(D2D1::Matrix3x2F::Scale(2.0f, 2.0f));

            if (borderBr && blueBr && goldBr)
            {
                // Clean 22x22 UAC-style shield badge at bottom-right
                const D2D1_RECT_F badge = D2D1::RectF(40.0f, 40.0f, 62.0f, 62.0f);
                rt->FillRoundedRectangle(D2D1::RoundedRect(badge, 5.0f, 5.0f), borderBr.Get());
                rt->FillRectangle(D2D1::RectF(42.5f, 42.5f, 51.0f, 51.0f), blueBr.Get());
                rt->FillRectangle(D2D1::RectF(51.0f, 42.5f, 59.5f, 51.0f), goldBr.Get());
                rt->FillRectangle(D2D1::RectF(42.5f, 51.0f, 51.0f, 59.5f), goldBr.Get());
                rt->FillRectangle(D2D1::RectF(51.0f, 51.0f, 59.5f, 59.5f), blueBr.Get());
            }

            if (FAILED(rt->EndDraw()))
                return baseIcon;

            {
                std::lock_guard<std::mutex> lock(s_badgeMutex);
                if (s_badgeCache.size() > 64)
                    s_badgeCache.clear();
                s_badgeCache.emplace(baseIcon, bmp);
            }
            return bmp;
        }

        void PopulateFolderSubItems(RingSlot& folderSlot, const std::wstring& folderPath, int maxItems, WindowTracker& tracker)
        {
            struct DirEntry
            {
                std::wstring name;
                std::wstring fullPath;
                bool isDir = false;
                ULONGLONG writeTime = 0;
            };

            std::vector<DirEntry> entries;
            const std::wstring pattern = folderPath + L"\\*";
            WIN32_FIND_DATAW fd{};
            HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
            if (find == INVALID_HANDLE_VALUE)
                return;

            do
            {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                    continue;
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0 &&
                    (fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) != 0)
                    continue;
                ULARGE_INTEGER ft{};
                ft.LowPart = fd.ftLastWriteTime.dwLowDateTime;
                ft.HighPart = fd.ftLastWriteTime.dwHighDateTime;
                DirEntry e;
                e.name = fd.cFileName;
                e.fullPath = folderPath + L"\\" + fd.cFileName;
                e.isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                e.writeTime = ft.QuadPart;
                entries.push_back(std::move(e));
            } while (FindNextFileW(find, &fd));
            FindClose(find);

            std::sort(entries.begin(), entries.end(), [](const DirEntry& a, const DirEntry& b) {
                return a.writeTime > b.writeTime;
            });

            const int eagerIconLimit = std::clamp(maxItems, 1, 6);
            constexpr int kMaxFolderScrollItems = 64;
            for (int i = 0; i < static_cast<int>(entries.size()) && i < kMaxFolderScrollItems; ++i)
            {
                RingSlot sub;
                sub.id = L"file-" + std::to_wstring(i);
                sub.kind = entries[i].isDir ? SlotKind::Folder : SlotKind::File;
                sub.label = entries[i].name;
                sub.pathOrUrl = entries[i].fullPath;
                if (i < eagerIconLimit)
                    sub.iconBitmap = tracker.GetShellIconBitmap(entries[i].fullPath);
                sub.isPinned = false;
                folderSlot.subItems.push_back(std::move(sub));
            }
        }

        template <typename Pred>
        void CollectMatchingExplorerWindows(
            const std::vector<AppWindowGroup>& running,
            std::vector<WindowEntry>& outWindows,
            Pred&& matchTitle)
        {
            for (const auto& grp : running)
            {
                const bool isExplorerGroup = IsExplorerExecutablePath(grp.exePath) ||
                    _wcsicmp(grp.processName.c_str(), L"explorer") == 0;
                if (!isExplorerGroup)
                    continue;
                for (const auto& w : grp.windows)
                {
                    if (matchTitle(w.title))
                        outWindows.push_back(w);
                }
            }
        }

        std::wstring GetLocalizedRecycleBinName()
        {
            std::wstring name = L"Recycle Bin";
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &pidl)) && pidl)
            {
                PWSTR display = nullptr;
                if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_NORMALDISPLAY, &display)) && display)
                {
                    if (display[0] != L'\0')
                        name = display;
                    CoTaskMemFree(display);
                }
                CoTaskMemFree(pidl);
            }
            return name;
        }

        RingSlot CreateSlotFromConfig(
            const PinnedSlotConfig& cfg,
            const std::vector<AppWindowGroup>& running,
            std::unordered_set<std::wstring>& consumedKeys,
            WindowTracker& tracker,
            IWICImagingFactory* wicFactory,
            const AppIndex* appIndex)
        {
            const std::wstring expanded = SlotModel::ExpandEnv(cfg.pathOrUrl);
            RingSlot slot;
            slot.id = cfg.id;
            slot.kind = cfg.kind;
            slot.label = cfg.label.empty() ? InferLabel(cfg.kind, expanded) : cfg.label;
            slot.pathOrUrl = expanded;
            slot.isPinned = true;
            slot.runAsAdmin = cfg.runAsAdmin;
            slot.arguments = SlotModel::ExpandEnv(cfg.arguments);
            slot.maxFolderItems = std::clamp(cfg.maxFolderItems, 1, 12);

            std::wstring resolvedExePath = expanded;
            if (cfg.kind == SlotKind::App)
            {
                const std::wstring explicitAumid = ExtractShellAppsFolderAumid(expanded);
                const std::wstring legacyPkgFamily = explicitAumid.empty()
                    ? ExtractWindowsAppsPackageFamilyFromPath(expanded)
                    : std::wstring();
                std::wstring pinAumid = explicitAumid;
                if (pinAumid.empty() && !legacyPkgFamily.empty())
                {
                    pinAumid = WindowTracker::ResolveAumidForPackageFamily(legacyPkgFamily);
                    if (!pinAumid.empty())
                        slot.pathOrUrl = MakeShellAppsFolderTarget(pinAumid);
                }

                const std::wstring key = WindowTracker::NormalizeAppKey(expanded, cfg.label);
                bool matched = false;
                auto bindGroup = [&](const AppWindowGroup& grp) {
                    slot.windows = grp.windows;
                    if (!grp.exePath.empty())
                        resolvedExePath = grp.exePath;
                    if (pinAumid.empty() && !grp.aumid.empty() && !legacyPkgFamily.empty())
                    {
                        pinAumid = grp.aumid;
                        slot.pathOrUrl = MakeShellAppsFolderTarget(pinAumid);
                    }
                    slot.iconBitmap = grp.iconBitmap ? grp.iconBitmap : tracker.GetShellIconBitmap(slot.pathOrUrl);
                    consumedKeys.insert(grp.normalizedKey);
                    matched = true;
                };

                // 1. Version-independent MSIX/UWP AUMID match (covers shell:AppsFolder\ and legacy WindowsApps pins)
                if (!pinAumid.empty() || !legacyPkgFamily.empty())
                {
                    for (const auto& grp : running)
                    {
                        if (!grp.aumid.empty() && DoesPinnedMsixMatchRunningAumid(expanded, pinAumid, grp.aumid))
                        {
                            bindGroup(grp);
                            break;
                        }
                    }
                }

                // 2. Exact path match for Win32 apps (including runAsAdmin apps so CMD/PowerShell Admin link to open windows)
                if (!matched && explicitAumid.empty())
                {
                    for (const auto& grp : running)
                    {
                        if (WindowTracker::AppKeysMatch(grp.normalizedKey, key))
                        {
                            bindGroup(grp);
                            break;
                        }
                    }
                }
                // 3. Fallback: match by executable filename (handles e.g. System32 vs SysWOW64 powershell.exe / cmd.exe)
                if (!matched && explicitAumid.empty() && !expanded.empty())
                {
                    const size_t slash = expanded.find_last_of(L"\\/");
                    const std::wstring cfgExeName = (slash != std::wstring::npos) ? expanded.substr(slash + 1) : expanded;
                    if (!cfgExeName.empty() && _wcsicmp(cfgExeName.c_str(), L"explorer.exe") != 0)
                    {
                        for (const auto& grp : running)
                        {
                            const size_t gSlash = grp.exePath.find_last_of(L"\\/");
                            const std::wstring gName = (gSlash != std::wstring::npos) ? grp.exePath.substr(gSlash + 1) : grp.exePath;
                            if (!gName.empty() && _wcsicmp(gName.c_str(), cfgExeName.c_str()) == 0)
                            {
                                bindGroup(grp);
                                break;
                            }
                        }
                    }
                }
                if (!matched)
                {
                    slot.iconBitmap = tracker.GetShellIconBitmap(slot.pathOrUrl);
                    if (!slot.iconBitmap && slot.pathOrUrl != expanded)
                        slot.iconBitmap = tracker.GetShellIconBitmap(expanded);
                }

                const bool isAppsFolderOnly = IsShellAppsFolderPath(resolvedExePath) ||
                    (!matched && !pinAumid.empty() && IsShellAppsFolderPath(slot.pathOrUrl));
                const std::wstring stem = isAppsFolderOnly ? std::wstring() : FileStemOfPath(resolvedExePath);
                const bool isExplorer = !isAppsFolderOnly && (IsExplorerExecutablePath(resolvedExePath) ||
                    _wcsicmp(stem.c_str(), L"explorer") == 0);
                if (isExplorer)
                {
                    auto explorerIcon = tracker.GetShellIconBitmap(!expanded.empty() ? expanded : resolvedExePath);
                    if (explorerIcon)
                        slot.iconBitmap = std::move(explorerIcon);
                }
                else if (!isAppsFolderOnly && _wcsicmp(stem.c_str(), L"control") == 0)
                {
                    CollectMatchingExplorerWindows(running, slot.windows, [](const std::wstring& title) {
                        return ExplorerWindowMatchesControlPanel(title);
                    });
                }

                std::wstring friendly;
                if (isExplorer)
                    friendly = L"File Explorer";
                else if (!pinAumid.empty() && appIndex)
                    friendly = appIndex->FindFriendlyNameForAumid(pinAumid);
                if (friendly.empty() && !isAppsFolderOnly)
                {
                    if (appIndex)
                        friendly = appIndex->FindFriendlyNameForExe(resolvedExePath);
                    if (friendly.empty())
                        friendly = AppIndex::ResolveExecutableFriendlyName(resolvedExePath);
                }
                if (!friendly.empty())
                {
                    AddAliasUnique(slot.searchAliases, friendly);
                    if (cfg.label.empty() || (!stem.empty() && _wcsicmp(cfg.label.c_str(), stem.c_str()) == 0))
                        slot.label = friendly;
                }
                if (isAppsFolderOnly)
                    resolvedExePath.clear();
            }
            else if (cfg.kind == SlotKind::File || cfg.kind == SlotKind::Folder || cfg.kind == SlotKind::Script)
            {
                slot.iconBitmap = tracker.GetShellIconBitmap(expanded);
                if (cfg.kind == SlotKind::Folder)
                {
                    PopulateFolderSubItems(slot, expanded, slot.maxFolderItems, tracker);
                    CollectMatchingExplorerWindows(running, slot.windows, [&](const std::wstring& title) {
                        return SlotModel::ExplorerWindowMatchesFolder(title, expanded);
                    });
                }
                else if (cfg.kind == SlotKind::File && expanded.rfind(L"ms-settings:", 0) == 0)
                {
                    for (const auto& grp : running)
                    {
                        if (IsSystemSettingsExePath(grp.exePath))
                        {
                            slot.windows = grp.windows;
                            consumedKeys.insert(grp.normalizedKey);
                            break;
                        }
                    }
                }
            }
            else if (cfg.kind == SlotKind::Website)
            {
                if (!cfg.iconCacheFile.empty() && cfg.iconCacheFile.rfind(L"builtin:", 0) != 0)
                {
                    const std::wstring fullIcon = (cfg.iconCacheFile.find(L':') != std::wstring::npos)
                        ? cfg.iconCacheFile
                        : (SwitcherConfig::AppDataDirectory() + L"\\" + cfg.iconCacheFile);
                    slot.iconBitmap = LoadImageFromFileWic(wicFactory, fullIcon);
                }
            }
            else if (cfg.kind == SlotKind::RecycleBin)
            {
                slot.iconBitmap = tracker.GetStockIconBitmap(IsRecycleBinFull() ? SIID_RECYCLERFULL : SIID_RECYCLER);
                const std::wstring recycleBinName = GetLocalizedRecycleBinName();
                CollectMatchingExplorerWindows(running, slot.windows, [&](const std::wstring& title) {
                    return SlotModel::ExplorerWindowMatchesRecycleBin(title, recycleBinName);
                });
            }
            else if (cfg.kind == SlotKind::Collection)
            {
                slot.iconBitmap = tracker.GetStockIconBitmap(SIID_FOLDER);
                for (const auto& child : cfg.items)
                    slot.subItems.push_back(CreateSlotFromConfig(child, running, consumedKeys, tracker, wicFactory, appIndex));
            }

            if (cfg.iconCacheFile.rfind(L"builtin:", 0) == 0)
            {
                auto builtinBmp = RenderBuiltinIconWic(wicFactory, cfg.iconCacheFile);
                if (builtinBmp)
                    slot.iconBitmap = std::move(builtinBmp);
            }
            else if (!cfg.iconCacheFile.empty() && cfg.kind != SlotKind::Website)
            {
                const std::wstring expandedIcon = SlotModel::ExpandEnv(cfg.iconCacheFile);
                const std::wstring fullIcon = (expandedIcon.find(L':') != std::wstring::npos ||
                    expandedIcon.rfind(L"\\\\", 0) == 0)
                    ? expandedIcon
                    : (SwitcherConfig::AppDataDirectory() + L"\\" + expandedIcon);
                auto customBmp = LoadImageFromFileWic(wicFactory, fullIcon);
                if (!customBmp)
                    customBmp = tracker.GetShellIconBitmap(fullIcon);
                if (customBmp)
                    slot.iconBitmap = std::move(customBmp);
            }

            if (cfg.runAsAdmin && slot.iconBitmap)
                slot.iconBitmap = OverlayAdminShieldBadge(wicFactory, slot.iconBitmap.Get());

            const HWND frontmost = tracker.LastActiveWindow();
            for (const auto& w : slot.windows)
            {
                if (frontmost && w.hwnd == frontmost)
                {
                    slot.isFrontmost = true;
                    break;
                }
            }

            PopulateSearchAliases(slot, cfg.label,
                cfg.kind == SlotKind::App ? resolvedExePath : std::wstring(), appIndex);
            return slot;
        }
    } // namespace

    bool SlotModel::ExplorerWindowMatchesFolder(const std::wstring& windowTitle, const std::wstring& expandedFolderPath)
    {
        return ::winrings::ExplorerWindowMatchesFolder(windowTitle, expandedFolderPath);
    }

    bool SlotModel::ExplorerWindowMatchesRecycleBin(const std::wstring& windowTitle, const std::wstring& localizedRecycleBinName)
    {
        return ::winrings::ExplorerWindowMatchesRecycleBin(windowTitle, localizedRecycleBinName);
    }

    std::wstring SlotModel::ExpandEnv(const std::wstring& input)
    {
        if (input.empty())
            return {};
        const DWORD needed = ExpandEnvironmentStringsW(input.c_str(), nullptr, 0);
        if (!needed)
            return input;
        std::wstring out(static_cast<size_t>(needed), L'\0');
        const DWORD actual = ExpandEnvironmentStringsW(input.c_str(), out.data(), needed);
        if (!actual)
            return input;
        if (!out.empty() && out.back() == L'\0')
            out.pop_back();
        return out;
    }

    std::vector<RingSlot> SlotModel::BuildRingSlots(
        HWND ignoreHwnd,
        const SwitcherConfig& config,
        WindowTracker& tracker,
        IWICImagingFactory* wicFactory,
        const AppIndex* appIndex,
        const std::wstring& profileId)
    {
        const RingProfileConfig& activeProf = config.ResolveProfile(profileId);
        const auto running = tracker.EnumerateGroupedWindows(ignoreHwnd);
        const HWND frontmost = tracker.LastActiveWindow();
        std::vector<RingSlot> slots;
        std::unordered_set<std::wstring> consumedKeys;

        for (const auto& pinned : activeProf.pinnedSlots)
        {
            if (pinned.hiddenFromRing)
                continue;
            if (static_cast<int>(slots.size()) >= config.maxSlots)
                break;
            slots.push_back(CreateSlotFromConfig(pinned, running, consumedKeys, tracker, wicFactory, appIndex));
        }

        if (activeProf.includeRunningApps)
        {
            for (const auto& grp : running)
            {
                if (static_cast<int>(slots.size()) >= config.maxSlots)
                    break;
                if (consumedKeys.count(grp.normalizedKey))
                    continue;
                RingSlot s;
                s.id = L"run-" + grp.normalizedKey;
                s.kind = SlotKind::App;
                const bool isExplorer = IsExplorerExecutablePath(grp.exePath) ||
                    _wcsicmp(grp.processName.c_str(), L"explorer") == 0;
                std::wstring friendly;
                if (isExplorer)
                    friendly = L"File Explorer";
                else if (!grp.aumid.empty() && appIndex)
                    friendly = appIndex->FindFriendlyNameForAumid(grp.aumid);
                if (friendly.empty() && appIndex && !grp.exePath.empty())
                    friendly = appIndex->FindFriendlyNameForExe(grp.exePath);
                if (friendly.empty() && !grp.exePath.empty())
                    friendly = AppIndex::ResolveExecutableFriendlyName(grp.exePath);
                s.label = !friendly.empty() ? friendly : grp.processName;
                s.pathOrUrl = PreferredPinTargetForRunningApp(grp.exePath, grp.aumid);
                if (isExplorer && !grp.exePath.empty())
                    s.iconBitmap = tracker.GetShellIconBitmap(grp.exePath);
                if (!s.iconBitmap)
                    s.iconBitmap = grp.iconBitmap;
                s.isPinned = false;
                s.windows = grp.windows;
                for (const auto& w : s.windows)
                {
                    if (frontmost && w.hwnd == frontmost)
                    {
                        s.isFrontmost = true;
                        break;
                    }
                }
                PopulateSearchAliases(s, grp.processName, grp.exePath, appIndex);
                slots.push_back(std::move(s));
            }
        }

        return slots;
    }

    RingSlot SlotModel::BuildSearchSlot(
        const PinnedSlotConfig& cfg,
        const std::vector<AppWindowGroup>& running,
        WindowTracker& tracker,
        IWICImagingFactory* wicFactory,
        const AppIndex* appIndex,
        const std::wstring& sourceProfileId)
    {
        std::unordered_set<std::wstring> scratchConsumed;
        RingSlot slot = CreateSlotFromConfig(cfg, running, scratchConsumed, tracker, wicFactory, appIndex);
        slot.isPinned = false;
        slot.isHiddenPin = true;
        slot.sourceProfileId = sourceProfileId.empty() ? L"default" : sourceProfileId;

        const std::wstring expanded = ExpandEnv(cfg.pathOrUrl);
        for (const auto& alias : BuildBasicSearchAliases(slot.label, expanded))
        {
            const std::wstring lowAlias = ToLowerFold(alias);
            bool exists = false;
            for (const auto& cur : slot.searchAliases)
            {
                if (ToLowerFold(cur) == lowAlias)
                {
                    exists = true;
                    break;
                }
            }
            if (!exists)
                slot.searchAliases.push_back(alias);
        }
        return slot;
    }

    bool SlotModel::ResolveShortcutTarget(
        const std::wstring& lnkPath,
        std::wstring& outTargetPath,
        std::wstring& outArguments,
        std::wstring& outWorkingDir)
    {
        outTargetPath.clear();
        outArguments.clear();
        outWorkingDir.clear();

        const std::wstring expandedLnk = ExpandEnv(lnkPath);
        if (expandedLnk.empty() || !EndsWithInsensitiveW(expandedLnk, L".lnk"))
            return false;

        Microsoft::WRL::ComPtr<IShellLinkW> shellLink;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(shellLink.GetAddressOf()))) || !shellLink)
        {
            return false;
        }
        Microsoft::WRL::ComPtr<IPersistFile> pf;
        if (FAILED(shellLink.As(&pf)) || !pf || FAILED(pf->Load(expandedLnk.c_str(), STGM_READ)))
            return false;

        wchar_t targetBuf[1024]{};
        if (FAILED(shellLink->GetPath(targetBuf, _countof(targetBuf), nullptr, SLGP_RAWPATH)) || !targetBuf[0])
            return false;

        std::wstring target = ExpandEnv(targetBuf);
        if (target.empty() || GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES)
            return false;

        outTargetPath = std::move(target);

        wchar_t argsBuf[2048]{};
        if (SUCCEEDED(shellLink->GetArguments(argsBuf, _countof(argsBuf))) && argsBuf[0])
            outArguments = argsBuf;

        wchar_t workBuf[1024]{};
        if (SUCCEEDED(shellLink->GetWorkingDirectory(workBuf, _countof(workBuf))) && workBuf[0])
            outWorkingDir = ExpandEnv(workBuf);

        return true;
    }

    void SlotModel::LaunchPathOrUrl(const std::wstring& pathOrUrl, const std::wstring& arguments, bool runAsAdmin)
    {
        if (pathOrUrl.empty())
            return;

        if (_wcsicmp(pathOrUrl.c_str(), L"winrings://power/switch-user") == 0)
        {
            bool ok = false;
            if (HMODULE wts = LoadLibraryExW(L"wtsapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
            {
                using WtsDisconnectFn = BOOL (WINAPI*)(HANDLE, DWORD, BOOL);
                if (auto fn = reinterpret_cast<WtsDisconnectFn>(GetProcAddress(wts, "WTSDisconnectSession")))
                    ok = fn(nullptr, 0xFFFFFFFFu /* WTS_CURRENT_SESSION */, FALSE) != FALSE;
                FreeLibrary(wts);
            }
            if (!ok)
                LockWorkStation();
            return;
        }
        if (_wcsicmp(pathOrUrl.c_str(), L"winrings://power/shutdown") == 0 ||
            _wcsicmp(pathOrUrl.c_str(), L"winrings://power/restart") == 0)
        {
            const bool isRestart = (_wcsicmp(pathOrUrl.c_str(), L"winrings://power/restart") == 0);
            const std::wstring exe = ExpandEnv(L"%SystemRoot%\\System32\\shutdown.exe");
            const wchar_t* args = isRestart ? L"/r /t 0" : L"/s /t 0";
            std::wstring cmd = L"\"" + exe + L"\" " + args;
            std::vector<wchar_t> buf(cmd.begin(), cmd.end());
            buf.push_back(L'\0');
            STARTUPINFOW si{ sizeof(si) };
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
            else
            {
                ShellExecuteW(nullptr, L"open", exe.c_str(), args, nullptr, SW_HIDE);
            }
            return;
        }
        if (_wcsicmp(pathOrUrl.c_str(), L"winrings://system/run-dialog") == 0)
        {
            ShellExecuteW(nullptr, L"open", L"explorer.exe",
                L"shell:::{2559a1f3-21d7-11d4-bdaf-00c04f60b9f0}", nullptr, SW_SHOWNORMAL);
            return;
        }
        if (_wcsicmp(pathOrUrl.c_str(), L"winrings://system/start-menu") == 0)
        {
            INPUT in[2]{};
            in[0].type = INPUT_KEYBOARD;
            in[0].ki.wVk = VK_LWIN;
            in[0].ki.dwExtraInfo = 0x5752494Eu; // kWinRingsInjectedExtra
            in[1].type = INPUT_KEYBOARD;
            in[1].ki.wVk = VK_LWIN;
            in[1].ki.dwFlags = KEYEVENTF_KEYUP;
            in[1].ki.dwExtraInfo = 0x5752494Eu;
            SendInput(2, in, sizeof(INPUT));
            return;
        }

        AllowSetForegroundWindow(ASFW_ANY);

        if (runAsAdmin && arguments.empty())
        {
            LaunchRunAsAdmin(pathOrUrl);
            return;
        }

        const std::wstring appsAumid = ExtractShellAppsFolderAumid(pathOrUrl);
        if (!appsAumid.empty() && arguments.empty())
        {
            Microsoft::WRL::ComPtr<IApplicationActivationManager> aam;
            if (SUCCEEDED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr,
                CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(aam.GetAddressOf()))) && aam)
            {
                DWORD pid = 0;
                if (SUCCEEDED(aam->ActivateApplication(appsAumid.c_str(), nullptr, AO_NONE, &pid)))
                {
                    if (pid != 0)
                        AllowSetForegroundWindow(pid);
                    return;
                }
            }
            const std::wstring appsTarget = MakeShellAppsFolderTarget(appsAumid);
            SHELLEXECUTEINFOW seiApp{ sizeof(seiApp) };
            seiApp.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOCLOSEPROCESS;
            seiApp.lpVerb = L"open";
            seiApp.lpFile = L"explorer.exe";
            seiApp.lpParameters = appsTarget.c_str();
            seiApp.nShow = SW_SHOWNORMAL;
            if (ShellExecuteExW(&seiApp) && seiApp.hProcess)
            {
                if (const DWORD launchedPid = GetProcessId(seiApp.hProcess))
                    AllowSetForegroundWindow(launchedPid);
                CloseHandle(seiApp.hProcess);
            }
            return;
        }

        const std::wstring expanded = ExpandEnv(pathOrUrl);
        if (expanded.empty())
            return;

        if (ShouldAttemptDeElevatedLaunch(IsCurrentProcessElevated(), runAsAdmin))
        {
            if (EndsWithInsensitiveW(expanded, L".lnk"))
            {
                std::wstring target;
                std::wstring lnkArgs;
                std::wstring workDir;
                if (ResolveShortcutTarget(expanded, target, lnkArgs, workDir))
                {
                    std::wstring mergedArgs = lnkArgs;
                    if (!arguments.empty())
                    {
                        if (!mergedArgs.empty())
                            mergedArgs.push_back(L' ');
                        mergedArgs += arguments;
                    }
                    if (IsDirectExecutablePath(target) &&
                        LaunchDeElevatedExecutable(target, mergedArgs, workDir))
                    {
                        return;
                    }
                }
            }
            else if (IsDirectExecutablePath(expanded))
            {
                if (LaunchDeElevatedExecutable(expanded, arguments, L""))
                    return;
            }
            else if (arguments.empty())
            {
                if (LaunchDeElevatedViaShellHandler(expanded))
                    return;
            }
        }

        if (runAsAdmin && EndsWithInsensitiveW(expanded, L".lnk"))
        {
            std::wstring target;
            std::wstring lnkArgs;
            std::wstring workDir;
            if (ResolveShortcutTarget(expanded, target, lnkArgs, workDir))
            {
                std::wstring mergedArgs = lnkArgs;
                if (!arguments.empty())
                {
                    if (!mergedArgs.empty())
                        mergedArgs.push_back(L' ');
                    mergedArgs += arguments;
                }
                SHELLEXECUTEINFOW sei{ sizeof(sei) };
                sei.fMask = SEE_MASK_FLAG_NO_UI;
                sei.lpVerb = L"runas";
                sei.lpFile = target.c_str();
                sei.lpParameters = mergedArgs.empty() ? nullptr : mergedArgs.c_str();
                sei.lpDirectory = workDir.empty() ? nullptr : workDir.c_str();
                sei.nShow = SW_SHOWNORMAL;
                ShellExecuteExW(&sei);
                return;
            }
        }

        SHELLEXECUTEINFOW sei{ sizeof(sei) };
        sei.fMask = (runAsAdmin ? 0 : SEE_MASK_FLAG_NO_UI) | SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = runAsAdmin ? L"runas" : L"open";
        sei.lpFile = expanded.c_str();
        sei.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
        sei.nShow = SW_SHOWNORMAL;
        if (ShellExecuteExW(&sei) && sei.hProcess)
        {
            if (const DWORD launchedPid = GetProcessId(sei.hProcess))
                AllowSetForegroundWindow(launchedPid);
            CloseHandle(sei.hProcess);
        }
    }

    void SlotModel::LaunchRunAsAdmin(const std::wstring& pathOrUrl)
    {
        const std::wstring expanded = ExpandEnv(pathOrUrl);
        if (expanded.empty())
            return;

        constexpr const wchar_t* kAppsPrefix = L"shell:AppsFolder\\";
        if (expanded.rfind(kAppsPrefix, 0) == 0)
        {
            const std::wstring aumid = expanded.substr(wcslen(kAppsPrefix));
            std::wstring resolved;
            if (ResolveKnownFolderAumidPath(aumid, resolved))
            {
                SHELLEXECUTEINFOW sei{ sizeof(sei) };
                sei.fMask = SEE_MASK_FLAG_NO_UI;
                sei.lpVerb = L"runas";
                sei.lpFile = resolved.c_str();
                sei.nShow = SW_SHOWNORMAL;
                ShellExecuteExW(&sei);
                return;
            }

            SHELLEXECUTEINFOW sei{ sizeof(sei) };
            sei.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI;
            sei.lpVerb = L"runas";
            sei.lpFile = expanded.c_str();
            sei.nShow = SW_SHOWNORMAL;
            ShellExecuteExW(&sei);
            return;
        }

        if (EndsWithInsensitiveW(expanded, L".lnk"))
        {
            std::wstring target;
            std::wstring args;
            std::wstring workDir;
            if (ResolveShortcutTarget(expanded, target, args, workDir))
            {
                SHELLEXECUTEINFOW sei{ sizeof(sei) };
                sei.fMask = SEE_MASK_FLAG_NO_UI;
                sei.lpVerb = L"runas";
                sei.lpFile = target.c_str();
                sei.lpParameters = args.empty() ? nullptr : args.c_str();
                sei.lpDirectory = workDir.empty() ? nullptr : workDir.c_str();
                sei.nShow = SW_SHOWNORMAL;
                ShellExecuteExW(&sei);
                return;
            }

            SHELLEXECUTEINFOW sei{ sizeof(sei) };
            sei.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI;
            sei.lpVerb = L"runas";
            sei.lpFile = expanded.c_str();
            sei.nShow = SW_SHOWNORMAL;
            ShellExecuteExW(&sei);
            return;
        }

        SHELLEXECUTEINFOW sei{ sizeof(sei) };
        sei.fMask = SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"runas";
        sei.lpFile = expanded.c_str();
        sei.nShow = SW_SHOWNORMAL;
        ShellExecuteExW(&sei);
    }

    void SlotModel::RevealInExplorer(const std::wstring& path)
    {
        const std::wstring expanded = ExpandEnv(path);
        if (expanded.empty())
            return;

        std::wstring revealTarget;
        constexpr const wchar_t* kAppsPrefix = L"shell:AppsFolder\\";
        if (expanded.rfind(kAppsPrefix, 0) == 0)
        {
            const std::wstring aumid = expanded.substr(wcslen(kAppsPrefix));
            std::wstring resolved;
            if (ResolveKnownFolderAumidPath(aumid, resolved))
            {
                revealTarget = std::move(resolved);
            }
            else
            {
                std::wstring pkgDir;
                if (ResolveAppxPackageInstallDir(aumid, pkgDir))
                {
                    const std::wstring manifest = pkgDir + L"\\AppxManifest.xml";
                    if (GetFileAttributesW(manifest.c_str()) != INVALID_FILE_ATTRIBUTES)
                    {
                        revealTarget = manifest;
                    }
                    else
                    {
                        ShellExecuteW(nullptr, L"open", L"explorer.exe", pkgDir.c_str(), nullptr, SW_SHOWNORMAL);
                        return;
                    }
                }
                else
                {
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:AppsFolder", nullptr, SW_SHOWNORMAL);
                    return;
                }
            }
        }
        else if (EndsWithInsensitiveW(expanded, L".lnk"))
        {
            std::wstring target;
            std::wstring args;
            std::wstring workDir;
            if (ResolveShortcutTarget(expanded, target, args, workDir))
                revealTarget = std::move(target);
            else
                revealTarget = expanded;
        }
        else
        {
            revealTarget = expanded;
        }

        const std::wstring params = L"/select,\"" + revealTarget + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
    }

    namespace
    {
        std::wstring BuildDoubleNullList(const std::vector<std::wstring>& paths)
        {
            std::wstring doubleNull;
            for (const auto& p : paths)
            {
                if (!p.empty())
                {
                    doubleNull += p;
                    doubleNull.push_back(L'\0');
                }
            }
            if (!doubleNull.empty())
                doubleNull.push_back(L'\0');
            return doubleNull;
        }
    }

    bool SlotModel::SendToRecycleBin(const std::vector<std::wstring>& paths)
    {
        const std::wstring doubleNull = BuildDoubleNullList(paths);
        if (doubleNull.empty())
            return false;

        SHFILEOPSTRUCTW op{};
        op.wFunc = FO_DELETE;
        op.pFrom = doubleNull.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
        return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
    }

    bool SlotModel::CopyFilesToFolder(const std::vector<std::wstring>& paths, const std::wstring& destFolder)
    {
        if (destFolder.empty())
            return false;
        const std::wstring srcList = BuildDoubleNullList(paths);
        if (srcList.empty())
            return false;

        std::wstring dstList = destFolder;
        dstList.push_back(L'\0');
        dstList.push_back(L'\0');

        SHFILEOPSTRUCTW op{};
        op.wFunc = FO_COPY;
        op.pFrom = srcList.c_str();
        op.pTo = dstList.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_RENAMEONCOLLISION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI;
        return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
    }

    bool SlotModel::EmptyRecycleBin(HWND ownerHwnd)
    {
        return SUCCEEDED(SHEmptyRecycleBinW(ownerHwnd, nullptr,
            SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND));
    }

    void SlotModel::FetchFaviconAsync(
        const std::wstring& url,
        std::function<void(std::wstring relativeIconPath)> onCompleted)
    {
        std::thread([url, cb = std::move(onCompleted)]() {
            URL_COMPONENTS uc{ sizeof(uc) };
            wchar_t scheme[32]{};
            wchar_t host[256]{};
            uc.lpszScheme = scheme;
            uc.dwSchemeLength = _countof(scheme);
            uc.lpszHostName = host;
            uc.dwHostNameLength = _countof(host);
            if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc) || !host[0])
            {
                if (cb) cb(L"");
                return;
            }

            std::wstring safeHost;
            for (wchar_t c : std::wstring(host))
            {
                if (std::iswalnum(c) || c == L'-' || c == L'.')
                    safeHost.push_back(c);
            }
            if (safeHost.empty())
            {
                if (cb) cb(L"");
                return;
            }

            const std::wstring appDir = SwitcherConfig::AppDataDirectory();
            const std::wstring iconsDir = appDir + L"\\icons";
            SHCreateDirectoryExW(nullptr, iconsDir.c_str(), nullptr);
            const std::wstring relPath = L"icons\\" + safeHost + L".ico";
            const std::wstring fullPath = appDir + L"\\" + relPath;
            if (GetFileAttributesW(fullPath.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                if (cb) cb(relPath);
                return;
            }

            std::wstring resultPath;
            HINTERNET session = WinHttpOpen(L"WinRings/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (session)
            {
                WinHttpSetTimeouts(session, 4000, 4000, 4000, 4000);
                const INTERNET_PORT port = uc.nPort ? uc.nPort : (uc.nScheme == INTERNET_SCHEME_HTTPS ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT);
                HINTERNET conn = WinHttpConnect(session, host, port, 0);
                if (conn)
                {
                    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
                    HINTERNET req = WinHttpOpenRequest(conn, L"GET", L"/favicon.ico", nullptr,
                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
                    if (req)
                    {
                        DWORD disableCookies = WINHTTP_DISABLE_COOKIES;
                        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &disableCookies, sizeof(disableCookies));
                        if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
                            WinHttpReceiveResponse(req, nullptr))
                        {
                            DWORD statusCode = 0;
                            DWORD statusSize = sizeof(statusCode);
                            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
                            if (statusCode == 200)
                            {
                                std::string data;
                                DWORD avail = 0;
                                while (WinHttpQueryDataAvailable(req, &avail) && avail > 0 && data.size() < 512 * 1024)
                                {
                                    const size_t offset = data.size();
                                    data.resize(offset + avail);
                                    DWORD read = 0;
                                    if (!WinHttpReadData(req, data.data() + offset, avail, &read) || read == 0)
                                    {
                                        data.resize(offset);
                                        break;
                                    }
                                    data.resize(offset + read);
                                }
                                if (!data.empty())
                                {
                                    HANDLE file = CreateFileW(fullPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                                    if (file != INVALID_HANDLE_VALUE)
                                    {
                                        DWORD written = 0;
                                        if (WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
                                            written == data.size())
                                        {
                                            resultPath = relPath;
                                        }
                                        CloseHandle(file);
                                    }
                                }
                            }
                        }
                        WinHttpCloseHandle(req);
                    }
                    WinHttpCloseHandle(conn);
                }
                WinHttpCloseHandle(session);
            }

            if (cb)
                cb(std::move(resultPath));
        }).detach();
    }
} // namespace winrings
