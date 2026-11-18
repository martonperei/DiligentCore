/*
 *  Copyright 2024-2026 Diligent Graphics LLC
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 *  In no event and under no legal theory, whether in tort (including negligence),
 *  contract, or otherwise, unless required by applicable law (such as deliberate
 *  and grossly negligent acts) or agreed to in writing, shall any Contributor be
 *  liable for any damages, including any direct, indirect, special, incidental,
 *  or consequential damages of any character arising as a result of this License or
 *  out of the use or inability to use the software (including but not limited to damages
 *  for loss of goodwill, work stoppage, computer failure or malfunction, or any and
 *  all other commercial damages or losses), even if such Contributor has been advised
 *  of the possibility of such damages.
 */

#include "SPIRVUtils.hpp"

#include "spirv.hpp"

#include <algorithm>
#include <cstddef>

#if DILIGENT_USE_SPIRV_CROSS_GLSL
#    include "SPIRVShaderResources.hpp" // required for diligent_spirv_cross
#    include "spirv_glsl.hpp"

#    include <mutex>
#endif

namespace Diligent
{

void WarmUpSPIRVCrossGLSLCompiler()
{
#if DILIGENT_USE_SPIRV_CROSS_GLSL
    static std::once_flag WarmUpFlag;

    std::call_once(WarmUpFlag, []() {
        // Force SPIRV-Cross to initialize its GLSL keyword tables before async shader tasks use them.
        static const uint32_t TrivialComputeShaderSPIRV[] =
            {
                0x07230203, 0x00010000, 0, 5, 0, // Header
                0x00020011, 1,                   // OpCapability Shader
                0x0003000e, 0, 1,                // OpMemoryModel Logical GLSL450
                0x0005000f, 5, 3, 0x6e69616d, 0, // OpEntryPoint GLCompute %3 "main"
                0x00060010, 3, 17, 1, 1, 1,      // OpExecutionMode %3 LocalSize 1 1 1
                0x00020013, 1,                   // %void = OpTypeVoid
                0x00030021, 2, 1,                // %fn = OpTypeFunction %void
                0x00050036, 1, 3, 0, 2,          // %3 = OpFunction %void None %fn
                0x000200f8, 4,                   // %4 = OpLabel
                0x000100fd,                      // OpReturn
                0x00010038                       // OpFunctionEnd
            };

        try
        {
            diligent_spirv_cross::CompilerGLSL Compiler{
                TrivialComputeShaderSPIRV,
                sizeof(TrivialComputeShaderSPIRV) / sizeof(TrivialComputeShaderSPIRV[0])};

            diligent_spirv_cross::CompilerGLSL::Options Options;
            Options.version = 450;
            Compiler.set_common_options(Options);
            (void)Compiler.compile();
        }
        catch (const std::exception& e)
        {
            LOG_WARNING_MESSAGE("Failed to warm up SPIRV-Cross GLSL compiler: ", e.what());
        }
        catch (...)
        {
            LOG_WARNING_MESSAGE("Failed to warm up SPIRV-Cross GLSL compiler.");
        }
    });
#endif
}

namespace
{

// Tests whether the string literal in SPIRV[First, End) is Name. A literal is nul-terminated and
// packs its first byte into the lowest-order byte of its first word.
bool SPIRVLiteralEquals(const std::vector<uint32_t>& SPIRV, size_t First, size_t End, const char* Name)
{
    const char* Char = Name;
    for (size_t c = 0; c < (End - First) * sizeof(uint32_t); ++c, ++Char)
    {
        if (*Char != static_cast<char>((SPIRV[First + c / 4] >> (c % 4 * 8)) & 0xFFu))
            return false;
        if (*Char == '\0')
            return true;
    }
    return false;
}

// Finds the first instruction with the opcode before the memory model whose string literal starts
// LiteralOffset words into it and is Name, and returns its position, or 0 if there is none. The
// capabilities, the extensions and the imports come before the memory model, which every module
// declares.
size_t FindSPIRVPreambleInstruction(const std::vector<uint32_t>& SPIRV, spv::Op Opcode, uint32_t LiteralOffset, const char* Name)
{
    constexpr size_t HeaderSize = 5;
    for (size_t i = HeaderSize; i < SPIRV.size();)
    {
        const uint32_t WordCount = SPIRV[i] >> 16u;
        const spv::Op  Op        = static_cast<spv::Op>(SPIRV[i] & 0xFFFFu);
        if (WordCount == 0 || i + WordCount > SPIRV.size() || Op == spv::OpMemoryModel)
            break;

        if (Op == Opcode && WordCount > LiteralOffset && SPIRVLiteralEquals(SPIRV, i + LiteralOffset, i + WordCount, Name))
            return i;
        i += WordCount;
    }
    return 0;
}

} // namespace

uint32_t FindSPIRVExtInstImport(const std::vector<uint32_t>& SPIRV, const char* Name)
{
    // The set's name follows the import's result id.
    const size_t Pos = FindSPIRVPreambleInstruction(SPIRV, spv::OpExtInstImport, 2, Name);
    return Pos != 0 ? SPIRV[Pos + 1] : 0;
}

bool SPIRVDeclaresExtension(const std::vector<uint32_t>& SPIRV, const char* Name)
{
    // The extension's name is the instruction's only operand.
    return FindSPIRVPreambleInstruction(SPIRV, spv::OpExtension, 1, Name) != 0;
}

std::vector<uint32_t> StripSPIRVReflection(const std::vector<uint32_t>& SPIRV)
{
    constexpr size_t HeaderSize = 5;
    if (SPIRV.size() < HeaderSize)
        return SPIRV;

    // The positions of the instructions to strip, and of the SPV_GOOGLE_decorate_string extension, which goes
    // only if no other decoration needs OpDecorateString.
    std::vector<size_t> Stripped;
    size_t              DecorateStringExtension = 0;
    bool                OtherUsesForDecorateString = false;
    for (size_t i = HeaderSize; i < SPIRV.size();)
    {
        const uint32_t WordCount = SPIRV[i] >> 16u;
        const spv::Op  Op        = static_cast<spv::Op>(SPIRV[i] & 0xFFFFu);
        if (WordCount == 0 || i + WordCount > SPIRV.size())
            break;

        switch (Op)
        {
            case spv::OpDecorateStringGOOGLE:
            case spv::OpMemberDecorateStringGOOGLE:
            {
                // The decoration follows the target, and for a member decoration the member's index.
                const size_t DecorationWord = Op == spv::OpDecorateStringGOOGLE ? 2 : 3;
                if (WordCount <= DecorationWord)
                    break;
                const spv::Decoration Decoration = static_cast<spv::Decoration>(SPIRV[i + DecorationWord]);
                if (Decoration == spv::DecorationHlslSemanticGOOGLE || Decoration == spv::DecorationUserTypeGOOGLE)
                    Stripped.push_back(i);
                else
                    OtherUsesForDecorateString = true;
                break;
            }

            case spv::OpDecorateId:
                if (WordCount > 2 && static_cast<spv::Decoration>(SPIRV[i + 2]) == spv::DecorationHlslCounterBufferGOOGLE)
                    Stripped.push_back(i);
                break;

            case spv::OpExtension:
                if (SPIRVLiteralEquals(SPIRV, i + 1, i + WordCount, "SPV_GOOGLE_hlsl_functionality1") ||
                    SPIRVLiteralEquals(SPIRV, i + 1, i + WordCount, "SPV_GOOGLE_user_type"))
                    Stripped.push_back(i);
                else if (SPIRVLiteralEquals(SPIRV, i + 1, i + WordCount, "SPV_GOOGLE_decorate_string"))
                    DecorateStringExtension = i;
                break;

            default:
                break;
        }
        i += WordCount;
    }
    if (DecorateStringExtension != 0 && !OtherUsesForDecorateString)
        Stripped.push_back(DecorateStringExtension);
    if (Stripped.empty())
        return SPIRV;

    std::sort(Stripped.begin(), Stripped.end());
    std::vector<uint32_t> Result;
    Result.reserve(SPIRV.size());
    size_t Copied = 0;
    for (size_t Pos : Stripped)
    {
        Result.insert(Result.end(), SPIRV.begin() + Copied, SPIRV.begin() + Pos);
        Copied = Pos + (SPIRV[Pos] >> 16u);
    }
    Result.insert(Result.end(), SPIRV.begin() + Copied, SPIRV.end());
    return Result;
}

} // namespace Diligent
