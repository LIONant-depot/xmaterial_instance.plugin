#ifndef XMATERIAL_INSTANCE_IMPORT_COMPILER_H
#define XMATERIAL_INSTANCE_IMPORT_COMPILER_H
#pragma once

// The compiler half of xmaterial_instance_import.h: a geometry compiler hands the materials of its model to emit() and gets one virtual
// Material Instance per material (made from the PBR material of the settings) with virtual Textures in its slots:
//      SamplerAlbedo   the color map (its alpha, or the opacity map, cuts the surface out: then the instance uses the alpha test material),
//                      or the diffuse color when the model has none, or magenta when the one it names is not found (each a warning, and their sum)
//      SamplerNormal   the normal map (an OBJ "bump" map named like a normal map counts), or a flat normal
//      SamplerORME     occlusion, roughness, metalness and emission packed from the PBR maps of the model, or constants: roughness from the
//                      shininess, emission from the emissive color
// Every resource is written in Descriptors only when its text changed, so recompiling the geometry does not recompile its textures. What exists already
// is the user's (xresource_pipeline_virtual.h): the import makes what is missing and never updates what exists, a Material Instance (its base material, slots
// and params) or a Texture (its guid is made from its input: the same texture has the same input, so what it holds is the user's). The exceptions: a slot
// that still holds the magenta placeholder of a missing texture, or only constants (no map was there), takes the texture once it is found. Reapplying the import is explicit (the editor's buttons).
// The includer defines STB_IMAGE_IMPLEMENTATION once (the alpha and size checks read the images).
#include "dependencies/xresource_pipeline_v2/source/xresource_pipeline_virtual.h"
#include "plugins/xmaterial_instance.plugin/source/xmaterial_instance_import.h"
#include "plugins/xmaterial_instance.plugin/source/xmaterial_intance_descriptor.h"
#include "plugins/xtexture.plugin/source/xtexture_rsc_descriptor.h"
#include "dependencies/xraw3d/source/xraw3d.h"
#include "dependencies/xblend_unzip/source/xblend_unzip.h"
#include "dependencies/stb/stb_image.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <set>
#include <unordered_map>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <vector>

namespace xmaterial_instance::import
{
    struct emitter
    {
        std::wstring                        m_ProjectPath;          // the project's root
        std::wstring                        m_Descriptors;          // where the descriptors of virtual resources live: the project's Descriptors (xresource_pipeline project_paths::m_Descriptors)
        std::wstring                        m_OwnerFolder;          // the descriptor folder of the geometry: where the list of what it made is kept (Virtual.txt)
        xresource::full_guid                m_Owner;                // the geometry
        std::wstring                        m_ModelPath;            // the model, relative to the project (its textures are relative to it)
        const settings&                     m_Settings;
        xresource_pipeline::dependencies&   m_Dependencies;
        std::function<void(std::string)>    m_Warning;
        std::function<void(std::string)>    m_Info;                 // optional: where a texture the model names was found, when it was looked for

        // One instance per material, in the order of the list
        void Emit(const std::vector<xraw3d::geom::material_instance>& Materials, const std::vector<xraw3d::geom::facet>& Facets = {}) noexcept
        {
            m_bHadList = m_Previous.Load(m_OwnerFolder);

            // A .blend is read through its extract (xblend_unzip, already made by the geometry's import): the textures sit beside its glTF
            if (std::filesystem::path(m_ModelPath).extension() == L".blend")
                m_ModelPath = std::filesystem::path(xblend_unzip::ExtractFolder(Full(m_ModelPath)) / L"scene.gltf").lexically_relative(m_ProjectPath).wstring();

            // The main material: of the ones the model gives no map at all, the one that covers the most of the model. It is the one the files named after the model are
            // for ("Velociraptor_Cor.jpeg"); the others take the maps nobody took (the feathers of a raptor are not its skin)
            std::vector<int> Count(Materials.size(), 0);
            for (const auto& F : Facets) if (F.m_iMaterialInstance >= 0 && F.m_iMaterialInstance < static_cast<int>(Count.size())) ++Count[F.m_iMaterialInstance];
            m_Main.clear();
            for (int Best = -1; const auto& M : Materials)
                if (!M.m_Name.ends_with("|Dupli") && !HasModelMaps(M) && Count[&M - Materials.data()] > Best) { Best = Count[&M - Materials.data()]; m_Main = M.m_Name; }

            // The main one first, the other materials, the instanced ones last: each is given the maps the ones before it did not take
            for (auto& M : Materials) if (M.m_Name == m_Main)                                         EmitMaterial(M);
            for (auto& M : Materials) if (M.m_Name != m_Main && !M.m_Name.ends_with("|Dupli"))        EmitMaterial(M);
            for (auto& M : Materials) if (M.m_Name.ends_with("|Dupli"))                               EmitMaterial(M);

            // The textures the model names that are not there: each was warned of where it was looked for, and the sum of them (a problem of the compile)
            if (!m_Missing.empty())
            {
                std::string First;
                for (std::size_t i = 0; i < m_Missing.size() && i < 5; ++i) First += (i ? ", " : "") + m_Missing[i];
                m_Warning(std::format("Import Materials: {} textures missing (their materials show magenta); first few: {}{}", m_Missing.size(), First, m_Missing.size() > 5 ? ", ..." : ""));
            }

            // What this compile made. What an earlier compile made and this one does not stays on disk, unused (the editor does not compile it)
            xresource_pipeline::virtual_rsc::owned_list Made;
            Made.m_Resources = m_Dependencies.m_VirtualResources;
            Made.Save(m_OwnerFolder);
        }

        //------------------------------------------------------------------------------------
        // (public only so that the emitter stays an aggregate the compilers fill by name)

        struct image_info { int m_Width = 0, m_Height = 0, m_Channels = 0; };

        std::map<std::string, xrsc::texture_ref>    m_Textures;     // by what they are made of: a texture several materials share is made once
        std::vector<std::string>                    m_Missing;      // the textures the model names that Resolve did not find (once each)
        std::set<std::wstring>                      m_Claimed;      // the maps (folded project paths) the materials took: what FindUnclaimed leaves

        xresource_pipeline::virtual_rsc::owned_list m_Previous;     // what the earlier compile of the geometry made (Virtual.txt)
        bool                                        m_bHadList = false;

        // Whether the model gives the material a map of its own (a texture link)
        static bool HasModelMaps(const xraw3d::geom::material_instance& M) noexcept
        {
            for (auto& P : M.m_Params) if (P.m_Type == xraw3d::geom::material_instance::params_type::TEXTURE && !P.m_Value.empty()) return true;
            return false;
        }

        static std::string Param(const xraw3d::geom::material_instance& M, std::string_view Name) noexcept
        {
            for (auto& P : M.m_Params) if (P.m_Name == Name) return P.m_Value;
            return {};
        }

        static std::array<float, 4> Floats(const std::string& Text, std::array<float, 4> Default) noexcept
        {
            std::array<float, 4> Out = Default;
            std::stringstream    Stream(Text);
            std::string          Item;
            for (int i = 0; i < 4 && std::getline(Stream, Item, ','); ++i) Out[i] = std::strtof(Item.c_str(), nullptr);
            return Out;
        }

        std::wstring Full(const std::wstring& ProjectRelative) const noexcept { return m_ProjectPath + L"\\" + ProjectRelative; }

        // A file name in lower case (what towlower knows), with .jpeg read as .jpg and .tiff as .tif: two names with the same key are the same texture
        static std::wstring Fold(std::wstring Text) noexcept
        {
            for (auto& c : Text) c = static_cast<wchar_t>(std::towlower(c));
            return Text;
        }
        static std::wstring NameKey(const std::filesystem::path& Name) noexcept
        {
            auto Ext = Fold(Name.extension().wstring());
            if      (Ext == L".jpeg") Ext = L".jpg";
            else if (Ext == L".tiff") Ext = L".tif";
            return Fold(Name.stem().wstring()) + Ext;
        }
        static bool IsImage(const std::filesystem::path& Name) noexcept
        {
            const auto Ext = Fold(Name.extension().wstring());
            for (const wchar_t* pExt : { L".png", L".jpg", L".jpeg", L".tga", L".bmp", L".tif", L".tiff", L".dds", L".hdr", L".exr", L".psd", L".gif", L".webp" })
                if (Ext == pExt) return true;
            return false;
        }
        // A path relative to the project as the project writes it: with \ on every platform. It goes in the descriptors and in the keys of the
        // virtual textures' guids, so a project compiled on Linux makes the same textures (the same guids) as on Windows.
        static std::wstring ProjectPath(const std::filesystem::path& Relative) noexcept
        {
            auto Path = Relative.lexically_normal().wstring();
            std::replace(Path.begin(), Path.end(), L'/', L'\\');
            return Path;
        }
        // A path as the project writes it (\, ProjectPath) or as a model names it (\ or /), as a path of this platform: std::filesystem splits only on / on Linux,
        // where "Assets\x\y.png" would be one file name (its stem the whole path, its parent the project)
        static std::filesystem::path Native(std::wstring Path) noexcept
        {
            for (auto& c : Path) if (c == L'\\' || c == L'/') c = static_cast<wchar_t>(std::filesystem::path::preferred_separator);
            return std::filesystem::path(std::move(Path));
        }
        // NameKey without what a file manager or a download adds to a copy's name: "x - Copy", "x - Copy (2)", "x (1)", "x_copy", "x-copy". The last resort of Resolve:
        // the texture the model names is next to it under such a name
        static std::wstring CopyKey(const std::filesystem::path& Name) noexcept
        {
            std::wstring Stem = Fold(Name.stem().wstring());
            const auto   Strip = [&]
            {
                if (Stem.ends_with(L")"))
                    if (const auto Open = Stem.rfind(L" ("); Open != std::wstring::npos && Open + 3 < Stem.size()
                        && std::all_of(Stem.begin() + Open + 2, Stem.end() - 1, [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
                    { Stem.erase(Open); return true; }
                for (const wchar_t* pSuffix : { L" - copy", L" copy", L"_copy", L"-copy" })
                    if (const std::wstring_view Suffix = pSuffix; Stem.ends_with(Suffix)) { Stem.erase(Stem.size() - Suffix.size()); return true; }
                return false;
            };
            while (Strip()) {}
            auto Ext = Fold(Name.extension().wstring());
            if      (Ext == L".jpeg") Ext = L".jpg";
            else if (Ext == L".tiff") Ext = L".tif";
            return Stem + Ext;
        }
        // A map the model does not name, found by the way artists name them: next to the color map, "<base>_<role>.<ext>" for a color map "<base>_<Diffuse|Albedo|BaseColor...>.<ext>"
        // ("Ch03_1001_Diffuse.png" and "Ch03_1001_Glossiness.png"; a copy's name counts, CopyKey). Tokens: the role's names, the first that has a file wins. Empty when there is none
        std::wstring Sibling(const std::wstring& ColorMap, std::initializer_list<const wchar_t*> Tokens) const noexcept
        {
            namespace fs = std::filesystem;
            if (ColorMap.empty()) return {};
            const fs::path Color = fs::path(m_ProjectPath) / Native(ColorMap);
            std::wstring   Base  = fs::path(CopyKey(Color.filename())).stem().wstring();
            for (const wchar_t* pRole : { L"basecolor", L"base_color", L"albedo", L"diffuse", L"colour", L"color", L"diff", L"col" })
                if (const std::wstring_view Role = pRole; Base.ends_with(Role) && Base.size() > Role.size())
                {
                    Base.erase(Base.size() - Role.size());
                    while (!Base.empty() && (Base.back() == L'_' || Base.back() == L'-' || Base.back() == L' ' || Base.back() == L'.')) Base.pop_back();
                    break;
                }
            if (Base.empty()) return {};
            std::error_code Ec;
            for (const wchar_t* pToken : Tokens)
                for (auto It = fs::directory_iterator(Color.parent_path(), Ec); !Ec && It != fs::directory_iterator(); It.increment(Ec))
                {
                    std::error_code F;
                    if (!It->is_regular_file(F)) continue;
                    const std::wstring Stem = fs::path(CopyKey(It->path().filename())).stem().wstring();
                    for (const wchar_t* pSeparator : { L"_", L"-", L" ", L"" })
                        if (Stem == Base + pSeparator + pToken)
                        {
                            const auto Relative = ProjectPath(fs::relative(It->path(), fs::path(m_ProjectPath), F));
                            if (!F && !Relative.starts_with(L"..")) return Relative;
                        }
                }
            return {};
        }
        static std::string UTF8(const std::filesystem::path& Path) noexcept { return xstrtool::UTF16ToUTF8(Path.wstring()); }

        // A texture path of the model, as the project sees it ("Assets\...", empty when it is not found or not in the project). The model's paths are
        // UTF-8, with \ or /, and exporters write paths of the artist's machine: absolute, or relative to a folder that is not there ("Model.fbm\x.png"
        // with the textures copied to a "textures" folder next to the model's). The first that exists is taken:
        //  1. the path as given: absolute, or relative to the model's folder
        //  2. its file name in the model's folder
        //  3. its file name in the usual texture folders of the model's folder and of its parent: textures, texture, tex, images, image, maps (any case),
        //     <model>.fbm and the folder the path names (an FBX exporter's .fbm)
        //  4. its file name anywhere under the asset's folder (the parent of the model's folder when that is "source", "sources" or "src", else the
        //     model's folder; and when the path climbs out of it, "..\BuildingTextures\x.png", the folder it climbs to: an OBJ's .mtl names its
        //     textures relative to itself; never above the project), the one closest to the model's folder first
        //  5. failing all that, the same search for the same name in another image format ("x.png" for "x.tga": a texture converted after the export)
        //  6. failing that, the same search for a file whose name is a copy's of it ("x - Copy.png" for "x.png", either way: CopyKey)
        // A file name matches whatever its case, and .jpg/.jpeg (.tif/.tiff) match each other (NameKey). What a search found is logged (m_Info).
        std::wstring Resolve(const std::string& Raw) noexcept
        {
            if (Raw.empty()) return {};
            const auto Missing = [&] { if (std::ranges::find(m_Missing, Raw) == m_Missing.end()) m_Missing.push_back(Raw); return std::wstring{}; };
            if (Raw[0] == '*') { m_Warning(std::format("Import Materials: the texture {} is embedded in the model, it is not imported", Raw)); return Missing(); }

            namespace fs = std::filesystem;
            std::error_code Ec;
            const fs::path  Project  = fs::path(m_ProjectPath).lexically_normal();
            const fs::path  ModelDir = (Project / Native(m_ModelPath)).lexically_normal().parent_path();

            // UTF-8 to wide: a narrow std::filesystem::path would read the bytes as the code page (on Windows), and lose any name that is not ASCII
            std::wstring Wide = xstrtool::UTF8ToUTF16(Raw);
            for (auto& c : Wide) if (c == L'\\' || c == L'/') c = static_cast<wchar_t>(fs::path::preferred_separator);
            const fs::path Path = fs::path(Wide).lexically_normal();
            const auto     Key  = NameKey(Path.filename());

            const auto IsFile = [](const fs::path& P) { std::error_code E; return fs::is_regular_file(P, E); };

            // The file of that name in Dir (any case), each folder looked in once
            std::vector<fs::path> Searched;
            const auto InFolder = [&](const fs::path& Dir) -> fs::path
            {
                std::error_code E;
                if (Dir.empty() || std::ranges::find(Searched, Dir) != Searched.end() || !fs::is_directory(Dir, E)) return {};
                Searched.push_back(Dir);
                for (auto It = fs::directory_iterator(Dir, E); !E && It != fs::directory_iterator(); It.increment(E))
                {
                    std::error_code F;
                    if (It->is_regular_file(F) && NameKey(It->path().filename()) == Key) return It->path();
                }
                return {};
            };

            fs::path Found;
            if      (Path.is_absolute()) { if (IsFile(Path)) Found = Path; }
            else if (IsFile(ModelDir / Path)) Found = ModelDir / Path;
            const bool bAsGiven = !Found.empty();

            // 2.
            if (Found.empty()) Found = InFolder(ModelDir);

            // 3.
            if (Found.empty())
            {
                const std::wstring Names[] = { L"textures", L"texture", L"tex", L"images", L"image", L"maps"
                                             , Fold(Native(m_ModelPath).stem().wstring() + L".fbm"), Fold(Path.parent_path().filename().wstring()) };
                for (const fs::path& Base : { ModelDir, ModelDir.parent_path() })
                {
                    std::error_code E;
                    for (auto It = fs::directory_iterator(Base, E); Found.empty() && !E && It != fs::directory_iterator(); It.increment(E))
                    {
                        std::error_code F;
                        if (!It->is_directory(F)) continue;
                        const auto Name = Fold(It->path().filename().wstring());
                        if (!Name.empty() && std::ranges::find(Names, Name) != std::end(Names)) Found = InFolder(It->path());
                    }
                    if (!Found.empty()) break;
                }
            }

            // 4.
            fs::path Root = ModelDir;
            if (const auto Name = Fold(ModelDir.filename().wstring()); Name == L"source" || Name == L"sources" || Name == L"src")
                if (const auto Up = ModelDir.parent_path(); !Up.lexically_relative(Project).empty() && !Up.lexically_relative(Project).wstring().starts_with(L".."))
                    Root = Up;
            // A relative path that climbs out of Root (its folder may not be there: the textures were moved to a sibling folder) widens the search to
            // where it climbs: the folder both Root and the path's folder are under
            if (!Path.is_absolute())
            {
                const fs::path Named = (ModelDir / Path).lexically_normal().parent_path();
                fs::path       Common;
                for (auto A = Root.begin(), B = Named.begin(); A != Root.end() && B != Named.end() && Fold(A->wstring()) == Fold(B->wstring()); ++A, ++B) Common /= *A;
                if (const auto Rel = Common.lexically_relative(Project); !Common.empty() && !Rel.empty() && !Rel.wstring().starts_with(L".."))
                    Root = Common;
            }
            const auto Closest = [&](auto&& KeyOf, const std::wstring& Want)
            {
                fs::path    Best;
                std::size_t BestDistance = SIZE_MAX;
                for (auto It = fs::recursive_directory_iterator(Root, fs::directory_options::skip_permission_denied, Ec); !Ec && It != fs::recursive_directory_iterator(); It.increment(Ec))
                {
                    std::error_code F;
                    if (!It->is_regular_file(F) || KeyOf(It->path().filename()) != Want) continue;
                    std::size_t Distance = 0;
                    for (const auto& Part : It->path().parent_path().lexically_relative(ModelDir)) { (void)Part; ++Distance; }
                    if (Distance < BestDistance || (Distance == BestDistance && It->path() < Best)) { BestDistance = Distance; Best = It->path(); }
                }
                return Best;
            };
            if (Found.empty()) Found = Closest([](const fs::path& N) { return NameKey(N); }, Key);
            // 5. the same name in another image format (the model names "x.tga", the textures were converted to "x.png")
            if (Found.empty())
                Found = Closest([](const fs::path& N) { return IsImage(N) ? Fold(N.stem().wstring()) : std::wstring(); }, Fold(Path.stem().wstring()));
            // 6.
            if (Found.empty()) Found = Closest([](const fs::path& N) { return CopyKey(N); }, CopyKey(Path.filename()));

            if (Found.empty())
            {
                std::string Where;
                for (const auto& Dir : Searched) Where += (Where.empty() ? "" : ", ") + UTF8(Dir);
                m_Warning(std::format("Import Materials: texture {} not found (looked in {}{}and in every folder under {})", Raw, Where, Where.empty() ? "" : ", ", UTF8(Root)));
                return Missing();
            }
            if (!bAsGiven && m_Info) m_Info(std::format("Import Materials: texture {} found as {}", Raw, UTF8(Found)));

            const auto Relative = ProjectPath(fs::relative(Found, Project, Ec));
            if (Ec || Relative.starts_with(L"..")) { m_Warning(std::format("Import Materials: texture {} is outside the project", UTF8(Found))); return Missing(); }
            return Relative;
        }

        // stb opens a file by a narrow name, which on Windows is the code page (not UTF-8): the file is opened here by its wide name
        static FILE* OpenImage(const std::wstring& Path) noexcept
        {
        #if defined(_WIN32)
            FILE* pFile = nullptr;
            return _wfopen_s(&pFile, Path.c_str(), L"rb") == 0 ? pFile : nullptr;
        #else
            return std::fopen(xstrtool::UTF16ToUTF8(Native(Path).wstring()).c_str(), "rb");      // (Full: the project's \)
        #endif
        }

        image_info Info(const std::wstring& Path) const noexcept
        {
            image_info I;
            FILE* pFile = OpenImage(Full(Path));
            if (!pFile) return I;
            if (!stbi_info_from_file(pFile, &I.m_Width, &I.m_Height, &I.m_Channels)) I = {};
            std::fclose(pFile);
            return I;
        }

        // Whether a color map with an alpha channel uses it (an exporter gives the color map as the opacity map whenever it has one)
        bool HasCutOut(const std::wstring& Path) const noexcept
        {
            if (Info(Path).m_Channels != 4) return false;
            FILE* pFile = OpenImage(Full(Path));
            if (!pFile) return false;
            int W, H, C;
            auto* pData = stbi_load_from_file(pFile, &W, &H, &C, 4);
            std::fclose(pFile);
            if (!pData) return false;
            bool bCut = false;
            for (int i = 0, n = W * H; i < n && !bCut; ++i) bCut = pData[i * 4 + 3] < 128;
            stbi_image_free(pData);
            return bCut;
        }

        // What an alpha holds (C137, Tomas 2026-11-27: "if a texture has a mix of 0 or 1 in the Alpha channel then is consider a punch throw
        // texture... otherwise... an alpha texture"), as Godot's Image::detect_alpha (core/io/image.cpp: < 2 or > 253 of 255 is 0 or 1): only 0
        // and 1 is a cut-out (CUT); values between blend (BLEND) once more than blend_share_v of the texels are between, so the soft edges of a
        // cut-out (leaves) keep it a cut-out. Channel: 3 the alpha of a color map (none without one), 0 the red of an opacity map
        enum class alpha_kind : std::uint8_t { NONE, CUT, BLEND };
        static constexpr float blend_share_v = 0.20f;      // ponytail: one share for every model. Bistro 2026-11-27: cut-outs <= 7.75 % between (cypress), real alphas >= 48 % (Ren hair, lens 100 %)
        alpha_kind AlphaOf(const std::wstring& Path, int Channel) const noexcept
        {
            if (Channel == 3 && Info(Path).m_Channels != 4) return alpha_kind::NONE;
            FILE* pFile = OpenImage(Full(Path));
            if (!pFile) return alpha_kind::NONE;
            int W, H, C;
            auto* pData = stbi_load_from_file(pFile, &W, &H, &C, 4);
            std::fclose(pFile);
            if (!pData) return alpha_kind::NONE;
            std::size_t nZero = 0, nBetween = 0;
            const std::size_t n = std::size_t(W) * std::size_t(H);
            for (std::size_t i = 0; i < n; ++i)
            {
                const auto A = pData[i * 4 + Channel];
                nZero += A < 2;  nBetween += A >= 2 && A <= 253;
            }
            stbi_image_free(pData);
            if (float(nBetween) > blend_share_v * float(n)) return alpha_kind::BLEND;
            return nZero + nBetween > 0 ? alpha_kind::CUT : alpha_kind::NONE;
        }

        // Whether a specular map's alpha holds anything: Bistro's _spec maps keep the roughness there (their mortar is the bright part; read as smoothness, mortar and
        // streaks were mirrors, Tomas 2026-11-04). An opaque one has none to give
        bool HasRoughnessInAlpha(const std::wstring& Path) const noexcept
        {
            if (Info(Path).m_Channels != 4 && Info(Path).m_Channels != 2) return false;
            FILE* pFile = OpenImage(Full(Path));
            if (!pFile) return false;
            int W = 0, H = 0, C = 0;
            auto* pData = stbi_load_from_file(pFile, &W, &H, &C, 4);
            std::fclose(pFile);
            if (!pData) return false;
            bool bVaries = false;
            for (int i = 1, n = W * H; i < n && !bVaries; ++i) bVaries = pData[i * 4 + 3] != pData[3];
            stbi_image_free(pData);
            return bVaries;
        }

        static std::string GuidHex(std::uint64_t Value) { return std::format("{:016X}", Value); }

        // Named like every resource folder: the guid without leading zeros (xresource_mgr loads by {:X})
        std::wstring DescriptorFolder(std::string_view Type, std::uint64_t Value) const noexcept
        {
            return std::format(L"{}\\{}\\{:02X}\\{:02X}\\{:X}.desc", m_Descriptors, xstrtool::To(Type), Value & 0xFF, (Value >> 8) & 0xFF, Value);
        }

        template<typename T_WRITE>
        static void WriteIfChanged(const std::wstring& Path, T_WRITE&& Write) noexcept { xresource_pipeline::virtual_rsc::WriteIfChanged(Path, std::forward<T_WRITE>(Write)); }

        // Whether the texture of a slot is gone: its descriptor does not exist (deleted as unused, or never made)
        bool IsGoneTexture(const xrsc::texture_ref Texture) const noexcept
        {
            std::error_code Ec;
            return !std::filesystem::exists(DescriptorFolder("Texture", Texture.m_Instance.m_Value) + L"\\Descriptor.txt", Ec);
        }

        // Whether a texture is only constants (no file in any of its mixes): what the import makes for a map the model does not have (a flat normal, the
        // constant ORME, the diffuse color)
        bool IsConstantTexture(const xrsc::texture_ref Texture) const noexcept
        {
            xtexture_rsc::descriptor     Descriptor;
            xproperty::settings::context C;
            if (Descriptor.Serialize(true, DescriptorFolder("Texture", Texture.m_Instance.m_Value) + L"\\Descriptor.txt", C)) return false;
            const auto* pORME   = std::get_if<xtexture_rsc::orme_input>(&Descriptor.m_InputVariant);     // (checked as the mix it compiles to)
            const auto  ORMEMix = pORME ? pORME->ToMix() : xtexture_rsc::mix_source{};
            const auto* pMix    = pORME ? &ORMEMix : std::get_if<xtexture_rsc::mix_source>(&Descriptor.m_InputVariant);
            return pMix && std::ranges::all_of(pMix->m_Inputs, [](const xtexture_rsc::mix& E) { return E.m_CopyFrom == xtexture_rsc::compositing_from::CUSTOM_CONSTANT; });
        }

        // Whether the generator made this texture: it is on the list of the earlier compile; with no list yet (a project from before the lists) a texture
        // whose Info links a Material Instance that links the geometry
        // The roughness of a constant ORME texture, -1 when it isn't one
        bool ORMEInvertsSpecularAlpha(const xrsc::texture_ref Texture) const noexcept      // (an import of 2026-11-04 took that alpha as smoothness)
        {
            xtexture_rsc::descriptor     Descriptor;
            xproperty::settings::context C;
            if (Descriptor.Serialize(true, DescriptorFolder("Texture", Texture.m_Instance.m_Value) + L"\\Descriptor.txt", C)) return false;
            const auto* pORME = std::get_if<xtexture_rsc::orme_input>(&Descriptor.m_InputVariant);
            return pORME && pORME->m_Roughness.m_bInvert && pORME->m_Roughness.m_CopyFrom == xtexture_rsc::compositing_from::A;
        }
        float ConstantORMERoughness(const xrsc::texture_ref Texture) const noexcept
        {
            xtexture_rsc::descriptor     Descriptor;
            xproperty::settings::context C;
            if (Descriptor.Serialize(true, DescriptorFolder("Texture", Texture.m_Instance.m_Value) + L"\\Descriptor.txt", C)) return -1.0f;
            if (!IsConstantTexture(Texture)) return -1.0f;
            if (const auto* pORME = std::get_if<xtexture_rsc::orme_input>(&Descriptor.m_InputVariant)) return pORME->m_Roughness.m_Constant;
            if (const auto* pMix = std::get_if<xtexture_rsc::mix_source>(&Descriptor.m_InputVariant))        // (an older import's)
                for (const auto& E : pMix->m_Inputs) if (E.m_CopyTo == xtexture_rsc::compositing_to::G) return E.m_Constant;
            return -1.0f;
        }

        bool IsGenerated(const xrsc::texture_ref Texture) noexcept
        {
            const xresource::full_guid Guid{ Texture.m_Instance, xtexture_rsc::resource_type_guid_v };
            if (m_Previous.Contains(Guid)) return true;
            if (m_bHadList) return false;

            auto Parents = [&](std::string_view Type, xresource::full_guid G)
            {
                xresource_pipeline::info Info;
                xproperty::settings::context C;
                if (Info.Serialize(true, DescriptorFolder(Type, G.m_Instance.m_Value) + L"\\Info.txt", C)) return std::vector<xresource::full_guid>{};
                return Info.m_RscLinks;
            };
            for (auto& Instance : Parents("Texture", Guid))
                for (auto& Owner : Parents("MaterialInstance", Instance))
                    if (Owner == m_Owner) return true;
            return false;
        }

        // A virtual texture, made once per key
        xrsc::texture_ref Texture(const std::string& Key, const std::string& Name, xresource::full_guid Parent, std::function<void(xtexture_rsc::descriptor&)> Setup) noexcept
        {
            if (auto It = m_Textures.find(Key); It != m_Textures.end()) return It->second;

            xrsc::texture_ref Ref{ .m_Instance = xresource::instance_guid::GenerateGUIDCopy(std::format("{}_texture_{}", GuidHex(m_Owner.m_Instance.m_Value), Key).c_str()) };
            const auto Folder = DescriptorFolder("Texture", Ref.m_Instance.m_Value);
            std::error_code Ec;
            std::filesystem::create_directories(Folder, Ec);

            xtexture_rsc::descriptor Desc;
            Desc.m_UWrap = Desc.m_VWrap = xtexture_rsc::wrap_type::WRAP;
            Setup(Desc);
            if (!xresource_pipeline::virtual_rsc::EmitDescriptor(Folder, Desc, [](xtexture_rsc::descriptor&, const xtexture_rsc::descriptor&) {}))        // a texture has its guid from what it is made of: the same guid has the same input, so what it holds now is the user's
                m_Warning(std::format("Import Materials: the descriptor of the texture {} could not be read: it is left as it is", Name));
            xresource_pipeline::virtual_rsc::EmitInfo(Folder, Ref, Name, Parent);

            m_Dependencies.m_VirtualResources.push_back(Ref);
            return m_Textures[Key] = Ref;
        }

        static xtexture_rsc::mix Constant(float Value, xtexture_rsc::compositing_to To) noexcept
        {
            xtexture_rsc::mix Mix;
            Mix.m_CopyFrom = xtexture_rsc::compositing_from::CUSTOM_CONSTANT;
            Mix.m_CopyTo   = To;
            Mix.m_Constant = std::clamp(Value, 0.0f, 1.0f);
            return Mix;
        }

        static xtexture_rsc::mix Channel(const std::wstring& File, xtexture_rsc::compositing_from From, xtexture_rsc::compositing_to To, bool bInvert = false) noexcept
        {
            xtexture_rsc::mix Mix;
            Mix.m_CopyFrom = From;
            Mix.m_CopyTo   = To;
            Mix.m_FileName = File;
            Mix.m_bInvert  = bInvert;
            return Mix;
        }

        static xtexture_rsc::mix_source Mixed(std::vector<xtexture_rsc::mix> Inputs) noexcept
        {
            xtexture_rsc::mix_source Source;
            Source.m_Inputs = std::move(Inputs);
            return Source;
        }

        static xtexture_rsc::single_input Single(const std::wstring& File) noexcept
        {
            xtexture_rsc::single_input Input;
            Input.m_FileName = File;
            return Input;
        }

        static std::string Stem(const std::wstring& Path) { return xstrtool::UTF16ToUTF8(Native(Path).stem().wstring()); }

        static bool LooksLikeNormalMap(const std::string& Path) noexcept
        {
            const auto Lower = xstrtool::ToLowerCopy(xstrtool::UTF16ToUTF8(Native(xstrtool::UTF8ToUTF16(Path)).stem().wstring()));
            for (auto* p : { "ddn", "normal", "nrm", "norm" }) if (Lower.find(p) != std::string::npos) return true;
            return Lower.ends_with("_n");
        }

        // A material the model gives no map for (an FBX that lost its texture links) may still have its maps next to the model, named after the material
        // or after the model: "ControlPanel_Albedo.png" for the material ControlPanel, "VelociraptorNormal.jpeg" for Velociraptor.fbx. For each name in turn
        // (the material's first), the first of the role's words that has a file wins, with "_", "-", " " or nothing between the two (the closest to the
        // model's folder, any image format, any case). Empty when there is none
        std::wstring FindByName(const std::vector<std::wstring>& Names, std::initializer_list<const char*> Words) const noexcept
        {
            namespace fs = std::filesystem;
            const fs::path Project  = fs::path(m_ProjectPath).lexically_normal();
            const fs::path ModelDir = (Project / Native(m_ModelPath)).lexically_normal().parent_path();
            fs::path       Root     = ModelDir;
            if (const auto Name = Fold(ModelDir.filename().wstring()); Name == L"source" || Name == L"sources" || Name == L"src")
                if (const auto Up = ModelDir.parent_path(); !Up.lexically_relative(Project).empty() && !Up.lexically_relative(Project).wstring().starts_with(L".."))
                    Root = Up;

            // Every image under the asset's folder, by its name (the closest to the model's folder when several share it)
            struct found { fs::path m_Path; std::size_t m_Distance; };
            std::unordered_map<std::wstring, found> Images;
            std::error_code Ec;
            for (auto It = fs::recursive_directory_iterator(Root, fs::directory_options::skip_permission_denied, Ec); !Ec && It != fs::recursive_directory_iterator(); It.increment(Ec))
            {
                std::error_code F;
                if (!It->is_regular_file(F) || !IsImage(It->path())) continue;
                std::size_t Distance = 0;
                for (const auto& Part : It->path().parent_path().lexically_relative(ModelDir)) { (void)Part; ++Distance; }
                auto& Slot = Images[Fold(It->path().stem().wstring())];
                if (Slot.m_Path.empty() || Distance < Slot.m_Distance || (Distance == Slot.m_Distance && It->path() < Slot.m_Path)) Slot = { It->path(), Distance };
            }

            for (const auto& Name : Names)
            {
                if (Name.empty()) continue;
                for (const char* pWord : Words)
                    for (const wchar_t* pSeparator : { L"_", L"-", L" ", L"" })
                    {
                        const auto It = Images.find(Fold(Name) + pSeparator + xstrtool::UTF8ToUTF16(pWord));
                        if (It == Images.end()) continue;
                        const auto Relative = ProjectPath(fs::relative(It->second.m_Path, Project, Ec));
                        if (!Ec && !Relative.starts_with(L"..")) return Relative;
                    }
            }
            return {};
        }

        // The maps of the model's folders that no material took, grouped by their name ("FeatherAlpha.png" and "FeatherNormal.jpeg" are the set "Feather"): the set that
        // has an opacity map. What the instanced cards of a particle system are drawn with when the model gives them no maps of their own
        struct unclaimed { std::wstring m_Diffuse, m_Normal, m_Rough, m_Gloss, m_Metal, m_AO, m_Opacity, m_Emissive; };
        std::map<std::string, unclaimed> m_Taken;      // the unclaimed maps a material took (its instanced cards take the same)
        std::string                      m_Main;       // the main material (see Emit)
        unclaimed FindUnclaimed() const noexcept
        {
            namespace fs = std::filesystem;
            const fs::path Project  = fs::path(m_ProjectPath).lexically_normal();
            const fs::path ModelDir = (Project / Native(m_ModelPath)).lexically_normal().parent_path();
            fs::path       Root     = ModelDir;
            if (const auto Name = Fold(ModelDir.filename().wstring()); Name == L"source" || Name == L"sources" || Name == L"src")
                if (const auto Up = ModelDir.parent_path(); !Up.lexically_relative(Project).empty() && !Up.lexically_relative(Project).wstring().starts_with(L".."))
                    Root = Up;

            struct role { std::wstring unclaimed::* m_Member; std::vector<std::wstring> m_Words; };
            const std::vector<role> Roles =
            { { &unclaimed::m_Opacity,  { L"opacity", L"alpha", L"mask" } }
            , { &unclaimed::m_Normal,   { L"normalmap", L"normal", L"nrm", L"norm" } }
            , { &unclaimed::m_Rough,    { L"roughness", L"rough" } }
            , { &unclaimed::m_Gloss,    { L"glossiness", L"gloss", L"smoothness" } }
            , { &unclaimed::m_Metal,    { L"metalness", L"metallic", L"metal" } }
            , { &unclaimed::m_AO,       { L"ambientocclusion", L"occlusion", L"ao" } }
            , { &unclaimed::m_Emissive, { L"emissive", L"emission", L"emit" } }
            , { &unclaimed::m_Diffuse,  { L"basecolor", L"base_color", L"albedo", L"diffuse", L"colour", L"color", L"cor", L"diff", L"col" } }
            };

            std::map<std::wstring, unclaimed> Sets;
            std::error_code                   Ec;
            for (auto It = fs::recursive_directory_iterator(Root, fs::directory_options::skip_permission_denied, Ec); !Ec && It != fs::recursive_directory_iterator(); It.increment(Ec))
            {
                std::error_code F;
                if (!It->is_regular_file(F) || !IsImage(It->path())) continue;
                const auto Relative = ProjectPath(fs::relative(It->path(), Project, F));
                if (F || Relative.starts_with(L"..") || m_Claimed.contains(Fold(Relative))) continue;

                const std::wstring Stem = Fold(It->path().stem().wstring());
                for (const auto& Role : Roles)
                {
                    bool bFound = false;
                    for (const auto& Word : Role.m_Words)
                    {
                        if (Stem.size() <= Word.size() || !Stem.ends_with(Word)) continue;
                        std::wstring Base = Stem.substr(0, Stem.size() - Word.size());
                        while (!Base.empty() && (Base.back() == L'_' || Base.back() == L'-' || Base.back() == L' ' || Base.back() == L'.')) Base.pop_back();
                        if (Base.empty()) continue;
                        auto& Member = Sets[Base].*Role.m_Member;
                        if (Member.empty()) Member = Relative;
                        bFound = true;
                        break;
                    }
                    if (bFound) break;
                }
            }
            for (const auto& [Base, Set] : Sets) if (!Set.m_Opacity.empty()) return Set;
            return {};
        }

        // What a map is, told by its file name: a model's shininess slot holds a glossiness or a roughness, and only the name knows ("x_Rough.png" in the
        // slot of an FBX's shininess is a roughness). xLION is roughness based: a roughness is used as it is, only a glossiness is turned upside down
        static bool NameHas(const std::wstring& Path, std::initializer_list<const char*> Words) noexcept
        {
            const auto Lower = xstrtool::ToLowerCopy(xstrtool::UTF16ToUTF8(Native(Path).stem().wstring()));
            for (auto* p : Words) if (Lower.find(p) != std::string::npos) return true;
            return false;
        }

        // The material's template of slots (the material compiler leaves it in its log)
        bool LoadTemplate(xmaterial_instance::descriptor& D, xrsc::material_ref Material) noexcept
        {
            const auto Rel = std::format(L"Cache/Resources/Logs/Material/{:02X}/{:02X}/{:X}.log/MaterialInstance.txt"
                , Material.m_Instance.m_Value & 0xff, (Material.m_Instance.m_Value >> 8) & 0xff, Material.m_Instance.m_Value);
            const auto Path = std::format(L"{}/{}", m_ProjectPath, Rel);
            xtextfile::stream File;
            if (auto Err = File.Open(true, Path, xtextfile::file_type::TEXT); Err)
            {
                // Imported before its material was compiled: the instances are not made and, not on the geometry's list, were never compiled (C90). The
                // geometry depends on the template while it is missing: its arrival makes the geometry stale, and that compile makes them. (Only while
                // missing: the material rewrites it on every compile, which would recompile every imported model with it)
                if (std::ranges::find(m_Dependencies.m_Assets, Rel) == m_Dependencies.m_Assets.end()) m_Dependencies.m_Assets.push_back(Rel);
                return false;
            }
            xproperty::settings::context Context;
            if (auto Err = xproperty::sprop::serializer::Stream(File, D, Context); Err) return false;
            D.m_MaterialRef = Material;
            D.setupDefaults();
            return true;
        }

        void EmitMaterial(const xraw3d::geom::material_instance& M) noexcept
        {
            using to   = xtexture_rsc::compositing_to;
            using from = xtexture_rsc::compositing_from;

            const xresource::full_guid InstanceGuid = InstanceRef(m_Owner.m_Instance, M.m_Name);

            //
            // What the model gives
            //
            const bool bInstanced = M.m_Name.ends_with("|Dupli");      // the instances of a particle system (see xraw3d's ImportMaterials)
            const bool bModelSet  = !bInstanced && (m_Main.empty() || M.m_Name == m_Main || HasModelMaps(M));      // the files named after the model are for this material
            const auto RawDiffuse = Param(M, "DiffuseMap");
            auto       Diffuse   = Resolve(RawDiffuse);
            const auto RawOpacity = Param(M, "OpacityMap");
            auto       Opacity   = RawOpacity.empty() || RawOpacity == Param(M, "DiffuseMap") ? std::wstring{} : Resolve(RawOpacity);
            const auto RawHeight = Param(M, "HeightMap");
            auto       Normal    = !Param(M, "NormalMap").empty() ? Resolve(Param(M, "NormalMap")) : LooksLikeNormalMap(RawHeight) ? Resolve(RawHeight) : std::wstring{};
            auto       Rough     = Resolve(Param(M, "RoughnessMap"));
            auto       Gloss     = Rough.empty() ? Resolve(Param(M, "ShininessMap")) : std::wstring{};     // FBX's glossiness: the roughness upside down (R = 1 - Glossiness)
            if (!Gloss.empty() && NameHas(Gloss, { "rough" })) std::swap(Rough, Gloss);                  // ... unless its name says it is a roughness: nothing to do then
            if (!Rough.empty() && NameHas(Rough, { "gloss", "smooth" })) std::swap(Rough, Gloss);       // and a glossiness in the roughness slot is turned over
            auto       Metal     = Resolve(Param(M, "MetalnessMap"));
            auto       AO        = Resolve(Param(M, "AmbientOcclusionMap"));

            // What the model gives no map for is looked for by the material's own name: ControlPanel_Albedo.png for the material ControlPanel
            auto EmissiveMapFile = Resolve(Param(M, "EmissiveMap"));
            {
                const auto ByName = [&](std::wstring& Map, const char* pWhat, std::initializer_list<const char*> Words)
                {
                    if (!Map.empty() || bInstanced) return;      // (the instanced cards are given the unclaimed maps below)
                    Map = FindByName({ xstrtool::UTF8ToUTF16(M.m_Name), bModelSet ? Native(m_ModelPath).stem().wstring() : std::wstring{} }, Words);
                    if (!Map.empty() && m_Info) m_Info(std::format("Import Materials: material {}: the {} map is not named by the model, {} (named after the material or the model) is taken", M.m_Name, pWhat, UTF8(Map)));
                };
                if (RawDiffuse.empty())                                    ByName(Diffuse, "color",  { "albedo", "basecolor", "base_color", "diffuse", "color", "colour", "cor", "diff", "col" });
                if (Param(M, "NormalMap").empty() && Normal.empty())       ByName(Normal,  "normal", { "normal", "normalmap", "nrm", "norm" });
                if (Rough.empty() && Gloss.empty())
                {
                    ByName(Rough, "roughness", { "roughness", "rough" });
                    if (Rough.empty()) ByName(Gloss, "glossiness", { "glossiness", "gloss", "smoothness" });
                }
                ByName(Metal, "metalness", { "metallic", "metalness", "metal" });
                ByName(AO, "occlusion", { "ambientocclusion", "occlusion", "ao" });
                ByName(EmissiveMapFile, "emissive", { "emissive", "emission", "emit" });
            }

            // The maps for the materials that are not the main one (and the instanced cards of any): those no other material took. A material with its own maps, or
            // maps named after it, keeps them: only its gaps are filled
            if (bInstanced || !bModelSet)
            {
                unclaimed U;
                if (const auto It = bInstanced ? m_Taken.find(M.m_Name.substr(0, M.m_Name.size() - 6)) : m_Taken.end(); It != m_Taken.end()) U = It->second;
                else                                                                                                                     U = FindUnclaimed();
                const auto Take = [&](std::wstring& Map, const std::wstring& From, const char* pWhat)
                {
                    if (!Map.empty() || From.empty()) return;
                    Map = From;
                    if (m_Info) m_Info(std::format("Import Materials: material {}: the {} map is not named by the model, {} (no other material has it) is taken", M.m_Name, pWhat, UTF8(Map)));
                };
                Take(Diffuse, U.m_Diffuse, "color");  Take(Normal, U.m_Normal, "normal");   Take(Rough, U.m_Rough, "roughness"); Take(Gloss, U.m_Gloss, "glossiness");
                Take(Metal, U.m_Metal, "metalness");  Take(AO, U.m_AO, "occlusion");        Take(Opacity, U.m_Opacity, "opacity");
                // A map named alpha that has an alpha channel of its own is the color map with its cut-out ("FeatherAlpha.png": black feathers, their shape in the alpha),
                // not a mask in the red channel
                if (Diffuse.empty() && !Opacity.empty() && HasCutOut(Opacity))
                {
                    Diffuse = Opacity;
                    Opacity.clear();
                    if (m_Info) m_Info(std::format("Import Materials: material {}: {} has its own alpha channel: it is the color map, with its cut-out", M.m_Name, UTF8(Diffuse)));
                }
                if (!bInstanced) { U.m_Diffuse = Diffuse; U.m_Normal = Normal; U.m_Rough = Rough; U.m_Gloss = Gloss; U.m_Metal = Metal; U.m_AO = AO; U.m_Opacity = Opacity; m_Taken[M.m_Name] = U; }
            }

            // What the model does not name is looked for next to its color (or normal) map by name: Ch03_1001_Diffuse.png, Ch03_1001_Glossiness.png
            {
                const auto& Reference = !Diffuse.empty() ? Diffuse : Normal;
                const auto  Guess = [&](std::wstring& Map, const char* pWhat, std::initializer_list<const wchar_t*> Tokens)
                {
                    if (!Map.empty()) return;
                    Map = Sibling(Reference, Tokens);
                    if (!Map.empty() && m_Info) m_Info(std::format("Import Materials: material {}: the {} map is not named by the model, {} next to its color map is taken", M.m_Name, pWhat, UTF8(Map)));
                };
                Guess(AO, "occlusion", { L"ambientocclusion", L"occlusion", L"ao" });
                if (Rough.empty() && Gloss.empty())
                {
                    Guess(Rough, "roughness", { L"roughness", L"rough" });
                    if (Rough.empty()) Guess(Gloss, "glossiness", { L"glossiness", L"gloss", L"smoothness" });
                }
                Guess(Metal, "metalness", { L"metallic", L"metalness", L"metal" });
            }
            if (!bInstanced)
                for (const auto* pMap : { &Diffuse, &Normal, &Rough, &Gloss, &Metal, &AO, &Opacity, &EmissiveMapFile }) if (!pMap->empty()) m_Claimed.insert(Fold(*pMap));
            // No roughness or glossiness map: the roughness in the alpha of the specular map, when it has any
            auto SpecularMap = Rough.empty() && Gloss.empty() ? Resolve(Param(M, "SpecularMap")) : std::wstring{};
            if (!SpecularMap.empty() && !HasRoughnessInAlpha(SpecularMap)) SpecularMap.clear();
            const auto Color     = Floats(Param(M, "DiffuseColor"),  { 1, 1, 1, 1 });
            const auto Emissive  = Floats(Param(M, "EmissiveColor"), { 0, 0, 0, 1 });
            const float Shininess = std::strtof(Param(M, "ShininessFactor").c_str(), nullptr);
            const auto  Specular  = Floats(Param(M, "SpecularColor"), { 1, 1, 1, 1 });

            // Emission is ORME.a times the albedo: an emitter's albedo is its emissive color (brightest channel 1)
            const float EmissiveMax = std::max({ Emissive[0], Emissive[1], Emissive[2] });

            // A material with factors (the default PBR material: BaseColorFactor, RoughnessFactor, MetallicFactor, EmissiveColor): the model's constants go
            // there, over one white map shared by the model's materials, instead of a texture made for each material (render_settings_plan.md part two)
            std::vector<xmaterial_instance::override_entry> Factors;
            auto Decls = [&](xrsc::material_ref Material) { xmaterial_instance::material_layout L; L.Load(m_ProjectPath, Material); return std::move(L.m_Manifest.m_Decls); };
            auto Has   = [](const std::vector<xmaterial::param_decl>& D, std::initializer_list<const char*> Names)
            {
                return std::ranges::all_of(Names, [&](const char* pName) { return std::ranges::find(D, std::string(pName), &xmaterial::param_decl::m_Name) != D.end(); });
            };
            auto Factor = [&](const std::vector<xmaterial::param_decl>& D, const char* pName, xmaterial::float4v V)       // sparse: only what differs from the default
            {
                const auto& Decl = *std::ranges::find(D, std::string(pName), &xmaterial::param_decl::m_Name);
                const auto& Def  = Decl.m_Default;
                if (V.m_X == Def.m_X && V.m_Y == Def.m_Y && V.m_Z == Def.m_Z && V.m_W == Def.m_W) return;
                Factors.push_back({ .m_ID = Decl.m_ID, .m_Type = Decl.m_Type, .m_Value = V, .m_NameHint = pName });
            };
            auto White = [&]
            {
                return Texture("white", "White", InstanceGuid, [&](xtexture_rsc::descriptor& D)
                {
                    D.m_UsageType     = xtexture_rsc::usage_type::INTENSITY;
                    D.m_Compression   = xtexture_rsc::compression_format::RGBA_UNCOMPRESSED;
                    D.m_bSRGB         = false;
                    D.m_bGenerateMips = false;
                    D.m_InputVariant  = Mixed({ Constant(1, to::R), Constant(1, to::G), Constant(1, to::B), Constant(1, to::A) });
                });
            };

            //
            // The alpha (C137): what the material says first - a glTF's alphaMode (BLEND, MASK, OPAQUE; xraw3d's AlphaMode 2, 1, 0) - else what its
            // alpha holds (AlphaOf: only 0 and 1 cuts out, values between blend), else an opacity below 1 blends (glTF baseColorFactor.a, OBJ d)
            //
            const auto  AlphaMode = Param(M, "AlphaMode");                 // "" when the model has none (not a glTF)
            const float OpacityF  = Param(M, "OpacityFactor").empty() ? 1.0f : std::strtof(Param(M, "OpacityFactor").c_str(), nullptr);
            if (AlphaMode == "0") Opacity.clear();                         // opaque: the alpha is not a coverage (glTF 2.0, alphaMode)
            const alpha_kind TexAlpha = AlphaMode == "0" ? alpha_kind::NONE
                                      : !Opacity.empty() ? (AlphaOf(Opacity, 0) == alpha_kind::BLEND ? alpha_kind::BLEND : alpha_kind::CUT)     // (an opacity map is there to cut, at least)
                                      : !Diffuse.empty() ? AlphaOf(Diffuse, 3) : alpha_kind::NONE;
            const alpha_kind Alpha    = AlphaMode == "2" ? alpha_kind::BLEND : AlphaMode == "1" ? alpha_kind::CUT : AlphaMode == "0" ? alpha_kind::NONE
                                      : TexAlpha != alpha_kind::NONE ? TexAlpha : OpacityF < 1.0f ? alpha_kind::BLEND : alpha_kind::NONE;
            const bool  bAlphaTest  = Alpha == alpha_kind::CUT, bBlend = Alpha == alpha_kind::BLEND, bHasAlpha = bAlphaTest || bBlend;
            const auto  Chosen      = bAlphaTest ? m_Settings.m_AlphaTest : bBlend ? m_Settings.m_Translucent : m_Settings.m_Material;
            const auto  ChosenDecls = Decls(Chosen);            if (bHasAlpha && m_Info) m_Info(std::format("Import Materials: material {}: {} ({})", M.m_Name, bBlend ? "translucent" : "alpha tested"
                , AlphaMode == "2" ? "the model says BLEND" : AlphaMode == "1" ? "the model says MASK" : TexAlpha == alpha_kind::BLEND ? "its alpha has values between 0 and 1"
                : TexAlpha == alpha_kind::CUT ? "its alpha is only 0 and 1" : "its opacity is below 1"));
            // The alpha's texture: a cut-out's mips keep the coverage; a blended alpha is filtered as it is, and never in BC1's one bit
            const auto AlphaUsage = [&](xtexture_rsc::descriptor& D)
            {
                D.m_UsageType            = bBlend ? xtexture_rsc::usage_type::COLOR_AND_ALPHA : xtexture_rsc::usage_type::COLOR_AND_CUTOUT;
                D.m_Compression          = bBlend && m_Settings.AlbedoAlpha() == xtexture_rsc::compression_format::RGBA_BC1_A1 ? xtexture_rsc::compression_format::RGBA_BC7 : m_Settings.AlbedoAlpha();
                D.m_bFillAveColorByAlpha = true;
            };
            const std::string AlphaKey  = bBlend ? "|blend" : "";
            const char*       AlphaName = bBlend ? "alpha" : "cut out";

            //
            // Albedo
            //
            xrsc::texture_ref Albedo;
            bool              bFactorAlpha = false;        // the opacity went into the albedo's own factor or constant
            if (!Diffuse.empty())
            {
                if (bHasAlpha && !Opacity.empty())      // (maps of another size are brought to the largest by the texture compiler)
                {
                    Albedo = Texture(xstrtool::UTF16ToUTF8(Diffuse + L"|" + Opacity) + AlphaKey, Stem(Diffuse) + std::format(" (color, {})", AlphaName), InstanceGuid, [&](xtexture_rsc::descriptor& D)
                    {
                        AlphaUsage(D);
                        D.m_InputVariant = Mixed({ Channel(Diffuse, from::RGB, to::RGB), Channel(Opacity, from::R, to::A) });
                    });
                }
                else if (bHasAlpha && Info(Diffuse).m_Channels == 4)
                {
                    Albedo = Texture(xstrtool::UTF16ToUTF8(Diffuse + L"|alpha") + AlphaKey, Stem(Diffuse) + " (color and alpha)", InstanceGuid, [&](xtexture_rsc::descriptor& D)
                    {
                        AlphaUsage(D);
                        D.m_InputVariant = Single(Diffuse);
                    });
                }
                else
                {
                    Albedo = Texture(xstrtool::UTF16ToUTF8(Diffuse), Stem(Diffuse) + " (color)", InstanceGuid, [&](xtexture_rsc::descriptor& D)
                    {
                        D.m_UsageType    = xtexture_rsc::usage_type::COLOR;
                        D.m_Compression  = m_Settings.Albedo();
                        D.m_InputVariant = Single(Diffuse);
                    });
                }
            }
            else if (RawDiffuse.empty() && !Opacity.empty() && bHasAlpha)
            {
                // A cut-out (or a blend) with no color map (feathers): the color the model gives the material, with the opacity map in the alpha
                const auto C = EmissiveMax > 0 ? std::array{ Emissive[0] / EmissiveMax, Emissive[1] / EmissiveMax, Emissive[2] / EmissiveMax } : std::array{ Color[0], Color[1], Color[2] };
                Albedo = Texture(std::format("color_{:.3f}_{:.3f}_{:.3f}|{}{}", C[0], C[1], C[2], xstrtool::UTF16ToUTF8(Opacity), AlphaKey), Stem(Opacity) + std::format(" (color, {})", AlphaName), InstanceGuid, [&](xtexture_rsc::descriptor& D)
                {
                    AlphaUsage(D);
                    D.m_InputVariant         = Mixed({ Constant(C[0], to::R), Constant(C[1], to::G), Constant(C[2], to::B), Channel(Opacity, from::R, to::A) });
                });
            }
            else if (!RawDiffuse.empty())
            {
                // The model names a color map that is not there: magenta, so it shows (the summary of the compile lists it)
                Albedo = Texture("missing_texture", "Missing texture", InstanceGuid, [&](xtexture_rsc::descriptor& D)
                {
                    D.m_UsageType     = xtexture_rsc::usage_type::COLOR;
                    D.m_Compression   = xtexture_rsc::compression_format::RGBA_UNCOMPRESSED;
                    D.m_bSRGB         = false;
                    D.m_bGenerateMips = false;
                    D.m_InputVariant  = Mixed({ Constant(1, to::R), Constant(0, to::G), Constant(1, to::B), Constant(1, to::A) });
                });
            }
            else if (Has(ChosenDecls, { "BaseColorFactor" }))
            {
                const auto C = EmissiveMax > 0 ? std::array{ Emissive[0] / EmissiveMax, Emissive[1] / EmissiveMax, Emissive[2] / EmissiveMax } : std::array{ Color[0], Color[1], Color[2] };
                Albedo = White();
                Factor(ChosenDecls, "BaseColorFactor", { C[0], C[1], C[2], bBlend ? OpacityF : 1.0f });      // (the material multiplies the texture's alpha by it)
                bFactorAlpha = true;
            }
            else
            {
                const auto  C = EmissiveMax > 0 ? std::array{ Emissive[0] / EmissiveMax, Emissive[1] / EmissiveMax, Emissive[2] / EmissiveMax } : std::array{ Color[0], Color[1], Color[2] };
                const float A = bBlend ? OpacityF : 1.0f;
                Albedo = Texture(std::format("color_{:.3f}_{:.3f}_{:.3f}", C[0], C[1], C[2]) + (A < 1.0f ? std::format("_{:.3f}", A) : std::string{}), M.m_Name + " (color)", InstanceGuid, [&](xtexture_rsc::descriptor& D)
                {
                    D.m_UsageType    = A < 1.0f ? xtexture_rsc::usage_type::COLOR_AND_ALPHA : xtexture_rsc::usage_type::COLOR;
                    D.m_Compression  = xtexture_rsc::compression_format::RGBA_UNCOMPRESSED;
                    D.m_bSRGB        = false;               // the model's colors are linear
                    D.m_bGenerateMips = false;
                    D.m_InputVariant = Mixed({ Constant(C[0], to::R), Constant(C[1], to::G), Constant(C[2], to::B), Constant(A, to::A) });
                });
                bFactorAlpha = true;
            }
            // A blend's opacity over its color map's alpha (glTF: texture alpha x baseColorFactor.a), and a MASK's own cutoff
            if (bBlend && !bFactorAlpha && OpacityF < 1.0f && Has(ChosenDecls, { "BaseColorFactor" })) Factor(ChosenDecls, "BaseColorFactor", { 1, 1, 1, OpacityF });
            if (AlphaMode == "1" && Has(ChosenDecls, { "Alpha Cutoff" }))
                Factor(ChosenDecls, "Alpha Cutoff", { std::strtof(Param(M, "AlphaCutoff").c_str(), nullptr), 0, 0, 0 });

            //
            // Normal
            //
            const auto NormalRef = !Normal.empty()
                ? Texture(xstrtool::UTF16ToUTF8(Normal), Stem(Normal) + " (normal)", InstanceGuid, [&](xtexture_rsc::descriptor& D)
                {
                    D.m_UsageType    = xtexture_rsc::usage_type::TANGENT_NORMAL;
                    D.m_Compression  = m_Settings.Normal();
                    D.m_bSRGB        = false;
                    D.m_bNormalMapFlipY = m_Settings.m_bFlipNormalY;
                    D.m_bNormalizeNormals = m_Settings.m_bNormalizeNormals;
                    D.m_InputVariant = Single(Normal);
                })
                : Texture("flat_normal", "Flat normal", InstanceGuid, [&](xtexture_rsc::descriptor& D)
                {
                    D.m_UsageType     = xtexture_rsc::usage_type::TANGENT_NORMAL;
                    D.m_Compression   = xtexture_rsc::compression_format::RGBA_UNCOMPRESSED;
                    D.m_bSRGB         = false;
                    D.m_bGenerateMips = false;
                    D.m_InputVariant  = Mixed({ Constant(0.5f, to::R), Constant(0.5f, to::G), Constant(1, to::B), Constant(1, to::A) });
                });

            //
            // ORME: maps where the model has them (all one size, the texture compiler mixes them), constants for the rest
            //
            // the model's PBR factors when it has them (glTF, an OBJ's Pr / Pm), else the roughness of the Blinn-Phong exponent and no metal
            const auto  RoughnessParam = Param(M, "RoughnessFactor"), MetallicParam = Param(M, "MetallicFactor");
            const float Roughness = !RoughnessParam.empty() ? std::clamp(std::strtof(RoughnessParam.c_str(), nullptr), 0.0f, 1.0f)
                                  : std::max({ Specular[0], Specular[1], Specular[2] }) <= 0 ? 0.8f     // (no highlight at all, whatever its exponent)
                                  : Shininess > 0 ? std::pow(2.0f / (Shininess + 2.0f), 0.25f) : 0.8f;  // Blinn-Phong exponent to GGX alpha = sqrt(2 / (n + 2)), and the shaders square the roughness to get alpha
            const float Metallic  = !MetallicParam.empty() ? std::clamp(std::strtof(MetallicParam.c_str(), nullptr), 0.0f, 1.0f) : 0.0f;
            const float Emission  = EmissiveMax > 0 ? 1.0f : 0.0f;

            std::wstring Size;  // the first map (it names the texture): the texture compiler brings maps of other sizes to the largest
            auto Usable = [&](const std::wstring& Path, const char*) -> bool
            {
                if (Path.empty()) return false;
                if (Size.empty()) Size = Path;
                return true;
            };

            std::vector<xtexture_rsc::mix> Mixes;
            std::string Key = "orme";
            const bool bSharedRM = !Rough.empty() && Rough == Metal;       // glTF metallic-roughness: G and B
            if (Usable(AO, "occlusion"))    { Mixes.push_back(Channel(AO,    from::R, to::R)); Key += "|ao:" + xstrtool::UTF16ToUTF8(AO); }
            else                              Mixes.push_back(Constant(1, to::R));
            if (Usable(Rough, "roughness")) { Mixes.push_back(Channel(Rough, bSharedRM ? from::G : from::R, to::G)); Key += "|r:" + xstrtool::UTF16ToUTF8(Rough); }
            else if (Usable(Gloss, "glossiness")) { Mixes.push_back(Channel(Gloss, from::R, to::G, true)); Key += "|g:" + xstrtool::UTF16ToUTF8(Gloss); }
            else if (Usable(SpecularMap, "roughness")) { Mixes.push_back(Channel(SpecularMap, from::A, to::G)); Key += "|ra:" + xstrtool::UTF16ToUTF8(SpecularMap); }
            else                            { Mixes.push_back(Constant(Roughness, to::G)); Key += std::format("|r{:.3f}", Roughness); }
            if (Usable(Metal, "metalness")) { Mixes.push_back(Channel(Metal, bSharedRM ? from::B : from::R, to::B)); Key += "|m:" + xstrtool::UTF16ToUTF8(Metal); }
            else                            { Mixes.push_back(Constant(Metallic, to::B)); Key += std::format("|m{:.3f}", Metallic); }
            if (Usable(EmissiveMapFile, "emissive")) { Mixes.push_back(Channel(EmissiveMapFile, from::G, to::A)); Key += "|e:" + xstrtool::UTF16ToUTF8(EmissiveMapFile); }   // ponytail: G carries most of the luminance, a mix source for it would do better
            else                                      { Mixes.push_back(Constant(Emission, to::A));                Key += std::format("|e{:.0f}", Emission); }

            const bool bConstantORME = Size.empty();
            const auto ORMEDecls     = bConstantORME ? ChosenDecls : std::vector<xmaterial::param_decl>{};
            const bool bORMEFactors  = bConstantORME && Has(ORMEDecls, { "RoughnessFactor", "MetallicFactor", "EmissiveColor" });
            if (bORMEFactors)
            {
                Factor(ORMEDecls, "RoughnessFactor", { Roughness, 0, 0, 0 });
                Factor(ORMEDecls, "MetallicFactor",  { Metallic, 0, 0, 0 });
                Factor(ORMEDecls, "EmissiveColor",   { Emission, Emission, Emission, 1 });
            }
            const auto ORME = bORMEFactors ? White() : Texture(Key, (bConstantORME ? M.m_Name : Stem(Size)) + " (ORME)", InstanceGuid, [&](xtexture_rsc::descriptor& D)
            {
                D.m_UsageType     = xtexture_rsc::usage_type::ORME;              // data (occlusion, roughness, metalness, emission), not a color: no alpha coverage, no average-color fill
                D.m_Compression   = bConstantORME ? xtexture_rsc::compression_format::RGBA_UNCOMPRESSED : m_Settings.ORME();
                D.m_bSRGB         = false;
                D.m_bGenerateMips = !bConstantORME;

                // The four titled channels (the mixes above are O, R, M, E in that order)
                auto ToChannel = [](const xtexture_rsc::mix& M) { xtexture_rsc::orme_channel C; C.m_CopyFrom = M.m_CopyFrom; C.m_FileName = M.m_FileName; C.m_Constant = M.m_Constant; C.m_bInvert = M.m_bInvert; return C; };
                xtexture_rsc::orme_input In;
                In.m_Occlusion = ToChannel(Mixes[0]); In.m_Roughness = ToChannel(Mixes[1]); In.m_Metallic = ToChannel(Mixes[2]); In.m_Emissive = ToChannel(Mixes[3]);
                D.m_InputVariant  = std::move(In);
            });

            //
            // The instance
            //
            xmaterial_instance::descriptor Instance;
            const auto Material = Chosen;
            if (!LoadTemplate(Instance, Material))
            {
                m_Warning(std::format("Import Materials: material {}: the material {:016X} has no template of its slots yet (compile it first): its instance is not made", M.m_Name, Material.m_Instance.m_Value));
                // C102: skipped is not removed - an instance an earlier compile made stays this geometry's (a fresh project compiles the geometry before its material)
                if (m_Previous.Contains(InstanceGuid)) m_Dependencies.m_VirtualResources.push_back(InstanceGuid);
                return;
            }

            for (std::size_t i = 0; i < Instance.m_lTextureDefaults.size(); ++i)
            {
                const auto& Slot = Instance.m_lTextureDefaults[i].m_Name;
                if      (Slot == "SamplerAlbedo") Instance.m_lTextures[i] = Albedo;
                else if (Slot == "SamplerNormal") Instance.m_lTextures[i] = NormalRef;
                else if (Slot == "SamplerORME")   Instance.m_lTextures[i] = ORME;
            }
            Instance.FoldLegacy();                                       // the slots the import set are overrides of the material's textures (v2)
            Instance.m_Overrides.insert(Instance.m_Overrides.end(), Factors.begin(), Factors.end());

            const auto Folder = DescriptorFolder("MaterialInstance", InstanceGuid.m_Instance.m_Value);
            std::error_code Ec;
            std::filesystem::create_directories(Folder, Ec);
            if (!xresource_pipeline::virtual_rsc::EmitDescriptor(Folder, Instance, [&](xmaterial_instance::descriptor& Existing, const xmaterial_instance::descriptor& Fresh)
            {
                // An instance that exists is the user's, as a texture is: its base material, slots and params stay as they are. The one thing given to
                // it is a texture that was missing: a slot that still holds the magenta placeholder takes the texture the model names, now that it is found.
                // Likewise a slot that holds only constants (the flat normal, the constant ORME, the color of a model without a color map) takes the map
                // that the model, or the files next to its color map, give now: the constants were what the import made for want of a map.
                const xrsc::texture_ref Placeholder{ .m_Instance = xresource::instance_guid::GenerateGUIDCopy(std::format("{}_texture_missing_texture", GuidHex(m_Owner.m_Instance.m_Value)).c_str()) };
                for (auto& E : Existing.m_Overrides)
                {
                    if (E.m_Type != xmaterial::param_type::TEXTURE) continue;
                    const bool bPlaceholder = E.m_Texture == Placeholder || IsGoneTexture(E.m_Texture);      // a texture that is gone is a missing one
                    if (!bPlaceholder && !IsConstantTexture(E.m_Texture)) continue;
                    for (const auto& F : Fresh.m_Overrides)
                    {
                        if (F.m_ID != E.m_ID || F.m_Type != xmaterial::param_type::TEXTURE || F.m_Texture == Placeholder || F.m_Texture == E.m_Texture) continue;
                        if (!bPlaceholder && IsConstantTexture(F.m_Texture)) continue;       // constants for constants: the user's stay
                        E.m_Texture = F.m_Texture;
                        if (m_Info) m_Info(std::format("Import Materials: material {}: its {} {} is found, the slot takes it", M.m_Name, bPlaceholder ? "missing" : "constant", F.m_NameHint));
                    }
                }
                // That alpha inverted by an earlier import: the fresh slot
                for (auto& E : Existing.m_Overrides)
                {
                    if (E.m_Type != xmaterial::param_type::TEXTURE || E.m_NameHint != "SamplerORME" || !ORMEInvertsSpecularAlpha(E.m_Texture)) continue;
                    for (const auto& F : Fresh.m_Overrides) if (F.m_ID == E.m_ID && F.m_Type == xmaterial::param_type::TEXTURE) E.m_Texture = F.m_Texture;
                }
                // A roughness still exactly what the old Blinn-Phong conversion gave (GGX alpha stored as roughness: Ns 100 was a near mirror) was never the user's choice: the import's new value
                const float OldRoughness = Shininess > 0 ? std::sqrt(2.0f / (Shininess + 2.0f)) : 0.8f;
                for (auto& E : Existing.m_Overrides)
                {
                    if (E.m_Type == xmaterial::param_type::TEXTURE || E.m_NameHint != "RoughnessFactor" || std::abs(E.m_Value.m_X - OldRoughness) > 1e-4f) continue;
                    for (const auto& F : Fresh.m_Overrides) if (F.m_ID == E.m_ID) E.m_Value = F.m_Value;
                }
                // ... or held by a constant ORME texture (before the factors): the fresh slot, and the factors that go with it
                bool bOldORME = false;
                for (auto& E : Existing.m_Overrides)
                {
                    if (E.m_Type != xmaterial::param_type::TEXTURE || E.m_NameHint != "SamplerORME") continue;
                    const float R = ConstantORMERoughness(E.m_Texture);
                    if (R < 0.0f || std::abs(R - OldRoughness) > 2e-3f) continue;
                    for (const auto& F : Fresh.m_Overrides) if (F.m_ID == E.m_ID && F.m_Type == xmaterial::param_type::TEXTURE) { E.m_Texture = F.m_Texture; bOldORME = true; }
                }
                if (bOldORME)
                    for (const auto& F : Fresh.m_Overrides)
                        if (F.m_Type != xmaterial::param_type::TEXTURE && std::ranges::find(Existing.m_Overrides, F.m_ID, &xmaterial_instance::override_entry::m_ID) == Existing.m_Overrides.end())
                            Existing.m_Overrides.push_back(F);
            }))
                m_Warning(std::format("Import Materials: the descriptor of the instance {} could not be read: it is left as it is", M.m_Name));
            xresource_pipeline::virtual_rsc::EmitInfo(Folder, InstanceGuid, M.m_Name, m_Owner);
            m_Dependencies.m_VirtualResources.push_back(InstanceGuid);
        }
    };
}

#endif
