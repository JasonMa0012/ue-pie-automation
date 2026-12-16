#pragma once

#include "CoreMinimal.h"

class SWidget;

namespace UE_PIE_Automation
{
	class FPIEViewportCapture;
	UE_PIE_AUTOMATION_API TSharedRef<SWidget> MakeVideoSettings();

	/** Capture one image per Request. Finish after the last requested frame has been presented. */
	class UE_PIE_AUTOMATION_API FPIEVideoCapture
	{
	public:
		explicit FPIEVideoCapture(const FString& InDirectory);
		~FPIEVideoCapture();
		void Request();
		FString Finish();

	private:
		TUniquePtr<FPIEViewportCapture> Capture;
		FString Directory;
		int32 Requested = 0;
	};

	/** Starts a hidden, independent Python process using the editor's Python distribution. */
	UE_PIE_AUTOMATION_API FProcHandle StartMediaWorker(const FString& Script, const FString& Arguments);
	UE_PIE_AUTOMATION_API FString VideoScript();
	UE_PIE_AUTOMATION_API bool DecodeVideo(const FString& Directory, const FString& Output, int32 Index = INDEX_NONE);
	bool VideoBusy();
	void ArchiveVideo(const FString& Directory, int32 Count, int32 FPS);
}
