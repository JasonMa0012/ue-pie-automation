#include "PIEVideoCapture.h"

#include "PIEViewportCapture.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"

namespace UE_PIE_Automation
{
	FPIEVideoCapture::FPIEVideoCapture(const FString& InDirectory)
		: Capture(MakeUnique<FPIEViewportCapture>()), Directory(InDirectory)
	{
		IFileManager::Get().MakeDirectory(*Directory, true);
		Capture->SetResolutionPercent(50);
		Capture->SetEnabled(true);
	}

	FPIEVideoCapture::~FPIEVideoCapture() = default;

	void FPIEVideoCapture::Request()
	{
		Capture->RequestCapture(Directory / FString::Printf(TEXT("frame_%05d.png"), Requested++));
	}

	FString FPIEVideoCapture::Finish()
	{
		Capture->SetEnabled(false);
		if (!Capture->GetLastError().IsEmpty()) return Capture->GetLastError();
		if (!Requested || Capture->GetCompletedCount() != Requested || Capture->GetPendingCount() || Capture->GetDroppedCount())
		{
			return FString::Printf(TEXT("Incomplete PIE capture: %d/%d"), Capture->GetCompletedCount(), Requested);
		}
		return {};
	}

	FString VideoScript()
	{
		return FPaths::ConvertRelativePathToFull(IPluginManager::Get().FindPlugin(TEXT("UE_PIE_Automation"))->GetBaseDir() / TEXT("Scripts/pie_video.py"));
	}

	FProcHandle StartMediaWorker(const FString& Script, const FString& Arguments)
	{
		FString Python = TEXT("python3");
#if PLATFORM_WINDOWS
		const FString Root = FPaths::ConvertRelativePathToFull(FPaths::EngineDir() / TEXT("Binaries/ThirdParty/Python3"));
		TArray<FString> Versions;
		IFileManager::Get().FindFiles(Versions, *(Root / TEXT("*")), false, true);
		Python = Root / TEXT("Win64/python.exe");
		for (const FString& Version : Versions)
		{
			const FString Candidate = Root / Version / TEXT("Win64/python.exe");
			if (FPaths::FileExists(Candidate)) { Python = Candidate; break; }
		}
#endif
		const FString Params = FString::Printf(TEXT("\"%s\" %s"), *Script, *Arguments);
		return FPlatformProcess::CreateProc(*Python, *Params, false, true, true, nullptr, -1, nullptr, nullptr);
	}

	bool DecodeVideo(const FString& Directory, const FString& Output, int32 Index)
	{
		FString Args = FString::Printf(TEXT("decode \"%s\" --output \"%s\""), *FPaths::ConvertRelativePathToFull(Directory), *FPaths::ConvertRelativePathToFull(Output));
		if (Index >= 0) Args += FString::Printf(TEXT(" --index %d"), Index);
		FProcHandle Process = StartMediaWorker(VideoScript(), Args);
		if (!Process.IsValid()) return false;
		FPlatformProcess::WaitForProc(Process);
		int32 Code = -1;
		FPlatformProcess::GetProcReturnCode(Process, &Code);
		FPlatformProcess::CloseProc(Process);
		return Code == 0;
	}

	static FProcHandle ArchiveProcess;

	bool VideoBusy()
	{
		if (!ArchiveProcess.IsValid()) return false;
		if (FPlatformProcess::IsProcRunning(ArchiveProcess)) return true;
		int32 Code = -1;
		FPlatformProcess::GetProcReturnCode(ArchiveProcess, &Code);
		FPlatformProcess::CloseProc(ArchiveProcess);
		if (Code != 0) UE_LOG(LogTemp, Warning, TEXT("PIE FFV1 archive failed. Check FFmpeg. Source PNGs retained."));
		return false;
	}

	void ArchiveVideo(const FString& Directory, int32 Count, int32 FPS)
	{
		if (VideoBusy()) return;
		ArchiveProcess = StartMediaWorker(VideoScript(), FString::Printf(TEXT("encode \"%s\" --expected %d --fps %d"),
			*FPaths::ConvertRelativePathToFull(Directory), Count, FPS));
		if (!ArchiveProcess.IsValid()) UE_LOG(LogTemp, Warning, TEXT("Could not start FFV1 worker. PNGs retained."));
	}
}
