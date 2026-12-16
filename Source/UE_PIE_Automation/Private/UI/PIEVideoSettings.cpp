#include "PIEVideoCapture.h"

#include "DesktopPlatformModule.h"
#include "Dom/JsonObject.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "IDesktopPlatform.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Text/STextBlock.h"

namespace UE_PIE_Automation
{
	namespace
	{
		// Both editor windows share one background process and the same progress.
		struct FVideoSetup
		{
			FProcHandle Process;
			FString Message;
			FString Binary;
			FString StatusFile;
			FString Version;
			bool bInstalling = false;
			bool bFailed = false;
			double NextRead = 0;

			FText Status() const
			{
				if (Process.IsValid()) return FText::FromString(bInstalling ? TEXT("FFmpeg: Installing…") : TEXT("FFmpeg: Checking…"));
				if (bFailed && Binary.IsEmpty()) return FText::FromString(TEXT("FFmpeg: Unavailable"));
				return FText::FromString(Binary.IsEmpty() ? TEXT("FFmpeg: Not Installed") : TEXT("FFmpeg: Installed"));
			}

			FText Details() const
			{
				FString Info = TEXT("FFmpeg is optional. After capture, PIE Studio encodes lossless FFV1 video in an MKV file.\n")
					TEXT("Source PNGs are removed only after every decoded frame matches the original.\n")
					TEXT("Without FFmpeg, recording and comparison use PNG sequences. Existing MKV files require FFmpeg.");
				if (!Binary.IsEmpty()) Info += FString::Printf(TEXT("\n\nVersion: %s\nPath: %s"), *Version, *Binary);
				if (Process.IsValid() || bFailed) Info += TEXT("\n\n") + Message;
				return FText::FromString(Info);
			}

			~FVideoSetup()
			{
				if (Process.IsValid()) FPlatformProcess::CloseProc(Process);
			}

			void Start(const FString& Action, const FString& File = {})
			{
				if (Process.IsValid()) return;
				bInstalling = Action == TEXT("install");
				bFailed = false;
				Message = TEXT("Checking FFmpeg and testing lossless encoding…");
				StatusFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectIntermediateDir() / TEXT("PIEVideoSetup")
					/ (FGuid::NewGuid().ToString() + TEXT(".json")));
				FString Args = FString::Printf(TEXT("%s \"%s\""), *Action, *StatusFile);
				if (!File.IsEmpty()) Args += FString::Printf(TEXT(" \"%s\""), *File);
				Process = StartMediaWorker(FPaths::GetPath(VideoScript()) / TEXT("pie_ffmpeg.py"), Args);
				if (!Process.IsValid())
				{
					bFailed = true;
					Message = TEXT("Could not start the configuration tool. Check the editor Python installation.");
				}
			}

			void Refresh()
			{
				if (!Process.IsValid() || FPlatformTime::Seconds() < NextRead) return;
				NextRead = FPlatformTime::Seconds() + 0.25;
				const bool bDone = !FPlatformProcess::IsProcRunning(Process);
				FString Data;
				TSharedPtr<FJsonObject> Json;
				if (FPaths::FileExists(StatusFile) && FFileHelper::LoadFileToString(Data, *StatusFile)
					&& FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Data), Json) && Json.IsValid())
				{
					Json->TryGetStringField(TEXT("message"), Message);
					if (bDone)
					{
						Json->TryGetStringField(TEXT("path"), Binary);
						Json->TryGetStringField(TEXT("version"), Version);
					}
				}
				else if (bDone) Message = TEXT("No result from the configuration tool. Please retry.");
				if (bDone)
				{
					int32 Code = -1;
					bFailed = !Json.IsValid() || !FPlatformProcess::GetProcReturnCode(Process, &Code) || Code != 0;
					FPlatformProcess::CloseProc(Process);
					IFileManager::Get().Delete(*StatusFile);
				}
			}
		};

		class SPIEVideoSettings final : public SCompoundWidget
		{
		public:
			SLATE_BEGIN_ARGS(SPIEVideoSettings) {}
			SLATE_END_ARGS()

			void Construct(const FArguments&)
			{
				static TSharedRef<FVideoSetup> Shared = MakeShared<FVideoSetup>();
				Setup = Shared;
				Setup->Start(TEXT("status"));
				ChildSlot
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 8, 0)
					[
						SNew(STextBlock)
						.Text_Lambda([this] { return Setup->Status(); })
						.ToolTipText_Lambda([this] { return Setup->Details(); })
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 4, 0)
					[
						SNew(SButton).Text(FText::FromString(TEXT("Select")))
						.ToolTipText(FText::FromString(TEXT("Choose an existing ffmpeg.exe. PIE Studio verifies FFV1 encoding and decoding before saving the path.\n")
							TEXT("The selected executable takes priority for this user. If verification fails, the previous selection is kept.")))
						.IsEnabled_Lambda([this] { return !Setup->Process.IsValid(); })
						.OnClicked_Lambda([this]
						{
							TArray<FString> Files;
							IDesktopPlatform* Desktop = FDesktopPlatformModule::Get();
							if (Desktop && Desktop->OpenFileDialog(FSlateApplication::Get().FindBestParentWindowHandleForDialogs(AsShared()),
								TEXT("Select FFmpeg executable"), FPaths::GetPath(Setup->Binary), TEXT(""), TEXT("FFmpeg|*.exe"), 0, Files) && Files.Num())
							{
								Setup->Start(TEXT("select"), FPaths::ConvertRelativePathToFull(Files[0]));
							}
							return FReply::Handled();
						})
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
					[
						SNew(SButton).Text(FText::FromString(TEXT("Install")))
						.ToolTipText(FText::FromString(TEXT("Find a working FFmpeg installation first. If one is available, it will be reused.\n")
							TEXT("Otherwise, download the recommended Windows x64 build to %LOCALAPPDATA%\\PIEStudio.\n")
							TEXT("PIE Studio verifies the SHA-256 checksum and tests FFV1 before use. No PATH changes or restart required.\n")
							TEXT("Hover over the FFmpeg status for progress and error details.")))
						.IsEnabled_Lambda([this] { return !Setup->Process.IsValid(); })
						.OnClicked_Lambda([this]
						{
							Setup->Start(TEXT("install"));
							return FReply::Handled();
						})
					]
				];
			}

			virtual void Tick(const FGeometry& Geometry, const double Time, const float Delta) override
			{
				SCompoundWidget::Tick(Geometry, Time, Delta);
				Setup->Refresh();
			}

		private:
			TSharedPtr<FVideoSetup> Setup;
		};
	}

	TSharedRef<SWidget> MakeVideoSettings()
	{
		return SNew(SPIEVideoSettings);
	}
}
