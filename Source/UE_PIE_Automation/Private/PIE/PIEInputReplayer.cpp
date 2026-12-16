#include "PIEInputReplayer.h"
#include "PIEViewportCapture.h"
#include "PIEVideoCapture.h"
#include "PIEContactSheet.h"
#include "PIESessionLog.h"
#include "PIEInputRecorder.h"
#include "UE_PIE_AutomationModule.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EditorWorldUtils.h"
#include "EngineUtils.h"
#include "FileHelpers.h"
#include "GameFramework/Actor.h"
#include "GameFramework/PlayerController.h"
#include "Kismet/GameplayStatics.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/FileManager.h"
#include "Misc/App.h"
#include "Misc/CoreDelegates.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Math/UnrealMathUtility.h"
#include "UnrealClient.h"
#include "UObject/UObjectGlobals.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/SpectatorPawn.h"
#include "Engine/DebugCameraController.h"
#include "GameFramework/WorldSettings.h"
#include "Engine/GameViewportClient.h"
#include "ImageUtils.h"
#include "Async/Async.h"

namespace UE_PIE_Automation
{
	namespace
	{
		// Strip anything that could escape the captures/ directory or break
		// the printf-built filename. Restricts to [A-Za-z0-9._-]; empty input
		// (or input that sanitizes to empty) becomes "capture".
		FString SanitizeCaptureName(const FString& In)
		{
			if (In.IsEmpty()) return TEXT("capture");
			FString Out;
			Out.Reserve(In.Len());
			for (TCHAR C : In)
			{
				if (FChar::IsAlnum(C) || C == TEXT('_') || C == TEXT('-') || C == TEXT('.'))
				{
					Out.AppendChar(C);
				}
				else
				{
					Out.AppendChar(TEXT('_'));
				}
			}
			Out.ReplaceInline(TEXT(".."), TEXT("__"));
			return Out.IsEmpty() ? FString(TEXT("capture")) : Out;
		}

		bool OpenReplayMap(const FSequence& Sequence, FString& OutError)
		{
			if (!GEditor || GEditor->IsPlaySessionRequestQueued())
			{
				OutError = TEXT("Cannot start replay while the editor is unavailable or another PIE launch is queued.");
				return false;
			}

			if (Sequence.WorldSegments.IsEmpty()) return true;

			const FString& TargetMap = Sequence.WorldSegments[0].Map;
			if (const UWorld* PlayWorld = GEditor->PlayWorld)
			{
				const FString CurrentMap = UWorld::RemovePIEPrefix(PlayWorld->GetOutermost()->GetName());
				if (CurrentMap == TargetMap) return true;
				OutError = FString::Printf(TEXT("Stop PIE on %s before replaying %s."), *CurrentMap, *TargetMap);
				return false;
			}

			const UWorld* EditorWorld = GEditor->GetEditorWorldContext().World();
			if (EditorWorld && EditorWorld->GetOutermost()->GetName() == TargetMap) return true;

			FString Filename;
			if (!FPackageName::IsValidLongPackageName(TargetMap, /*bIncludeReadOnlyRoots=*/true)
				|| !FPackageName::TryConvertLongPackageNameToFilename(TargetMap, Filename, FPackageName::GetMapPackageExtension())
				|| !FPaths::FileExists(Filename))
			{
				OutError = FString::Printf(TEXT("Recorded map is unavailable: %s"), *TargetMap);
				return false;
			}

			TArray<UPackage*> DirtyWorldPackages;
			FEditorFileUtils::GetDirtyWorldPackages(DirtyWorldPackages);
			if (!DirtyWorldPackages.IsEmpty())
			{
				OutError = FString::Printf(TEXT("Save modified levels before switching to %s for replay."), *TargetMap);
				return false;
			}

			if (!FEditorFileUtils::LoadMap(Filename, /*LoadAsTemplate=*/false, /*bShowProgress=*/false))
			{
				OutError = FString::Printf(TEXT("Could not open recorded map: %s"), *TargetMap);
				return false;
			}

			const UWorld* LoadedWorld = GEditor->GetEditorWorldContext().World();
			if (!LoadedWorld || LoadedWorld->GetOutermost()->GetName() != TargetMap)
			{
				OutError = FString::Printf(TEXT("Editor did not open recorded map: %s"), *TargetMap);
				return false;
			}
			return true;
		}
	}

	FPIEInputReplayer& FPIEInputReplayer::Get()
	{
		static FPIEInputReplayer Instance;
		return Instance;
	}

	void FPIEInputReplayer::Init()
	{
		if (BeginPIEHandle.IsValid()) return;
		BeginPIEHandle = FEditorDelegates::BeginPIE.AddLambda([this](bool bSim)
		{
			this->OnBeginPIE(bSim);
		});
		EndPIEHandle = FEditorDelegates::EndPIE.AddLambda([this](bool bSim)
		{
			this->OnEndPIE(bSim);
		});
	}

	void FPIEInputReplayer::Shutdown()
	{
		FPIEInputRouter::Get().EndReplay();
		if (BeginPIEHandle.IsValid()) FEditorDelegates::BeginPIE.Remove(BeginPIEHandle);
		if (EndPIEHandle.IsValid())   FEditorDelegates::EndPIE.Remove(EndPIEHandle);
		BeginPIEHandle.Reset();
		EndPIEHandle.Reset();
		if (bEndFrameBound && OnEndFrameHandle.IsValid())
		{
			FCoreDelegates::OnEndFrame.Remove(OnEndFrameHandle);
		}
		OnEndFrameHandle.Reset();
		bEndFrameBound = false;
		State = EReplayerState::Idle;
		bArmed = false;
		DriftFrames.Reset();
	}

	bool FPIEInputReplayer::LoadSourceFrames(const FString& CSVPath, FString& OutError)
	{
		FString Raw;
		if (!FFileHelper::LoadFileToString(Raw, *CSVPath))
		{
			OutError = FString::Printf(TEXT("Cannot read source CSV: %s"), *CSVPath);
			return false;
		}
		TArray<FString> Lines;
		Raw.ParseIntoArrayLines(Lines, false);
		if (Lines.Num() < 2)
		{
			OutError = TEXT("Source CSV has no rows");
			return false;
		}

		// Find header row (first non-# line).
		int32 HeaderIdx = 0;
		while (HeaderIdx < Lines.Num() && Lines[HeaderIdx].StartsWith(TEXT("#"))) HeaderIdx++;
		if (HeaderIdx >= Lines.Num()) return false;

		TArray<FString> Headers;
		Lines[HeaderIdx].ParseIntoArray(Headers, TEXT(","), false);
		auto FindCol = [&Headers](const TCHAR* Name) -> int32
		{
			for (int32 i = 0; i < Headers.Num(); ++i) if (Headers[i] == Name) return i;
			return -1;
		};

		const int32 ColFrame = FindCol(TEXT("frame"));
		const int32 ColTime  = FindCol(TEXT("time"));
		const int32 ColPx    = FindCol(TEXT("pos_x"));
		const int32 ColPy    = FindCol(TEXT("pos_y"));
		const int32 ColPz    = FindCol(TEXT("pos_z"));
		const int32 ColRy    = FindCol(TEXT("rot_yaw"));
		const int32 ColRp    = FindCol(TEXT("rot_pitch"));
		const int32 ColRr    = FindCol(TEXT("rot_roll"));
		const int32 ColVx    = FindCol(TEXT("vel_x"));
		const int32 ColVy    = FindCol(TEXT("vel_y"));
		const int32 ColVz    = FindCol(TEXT("vel_z"));
		const int32 ColS2    = FindCol(TEXT("speed2d"));
		const int32 ColMo    = FindCol(TEXT("montage"));
		// Tracked reflection paths live in columns prefixed with "t:". Map
		// each column index to the path so per-frame deltas can be computed.
		TArray<TPair<int32, FString>> TrackedCols;
		SourceTrackedPaths.Reset();
		for (int32 i = 0; i < Headers.Num(); ++i)
		{
			if (Headers[i].StartsWith(TEXT("t:")))
			{
				const FString Path = Headers[i].Mid(2);
				TrackedCols.Add(TPair<int32, FString>(i, Path));
				SourceTrackedPaths.Add(Path);
			}
		}

		auto ReadCol = [](const TArray<FString>& Cols, int32 Idx) -> double
		{
			if (Idx < 0 || Idx >= Cols.Num()) return 0.0;
			return FCString::Atod(*Cols[Idx]);
		};

		for (int32 i = HeaderIdx + 1; i < Lines.Num(); ++i)
		{
			if (Lines[i].IsEmpty()) continue;
			TArray<FString> Cols;
			Lines[i].ParseIntoArray(Cols, TEXT(","), false);
			FSourceFrame F;
			F.Frame = static_cast<uint64>(ReadCol(Cols, ColFrame));
			F.Time = ReadCol(Cols, ColTime);
			F.PawnLocation = FVector(ReadCol(Cols, ColPx), ReadCol(Cols, ColPy), ReadCol(Cols, ColPz));
			F.PawnRotation = FRotator(ReadCol(Cols, ColRp), ReadCol(Cols, ColRy), ReadCol(Cols, ColRr));
			F.PawnVelocity = FVector(ReadCol(Cols, ColVx), ReadCol(Cols, ColVy), ReadCol(Cols, ColVz));
			F.Speed2D = static_cast<float>(ReadCol(Cols, ColS2));
			if (ColMo >= 0 && ColMo < Cols.Num()) F.MontageSection = Cols[ColMo];
			for (const TPair<int32, FString>& TC : TrackedCols)
			{
				F.TrackedValues.Add(TC.Value, ReadCol(Cols, TC.Key));
			}
			SourceFrames.Add(F);
		}
		return true;
	}

	int32 FPIEInputReplayer::FindSourceFrameForTimeline(double TimelineElapsedMs)
	{
		if (SourceFrames.Num() == 0) return INDEX_NONE;

		const double TargetTime = SourceFrames[0].Time + FMath::Max(0.0, TimelineElapsedMs) / 1000.0;
		while (SourceFrameCursor + 1 < SourceFrames.Num()
			&& SourceFrames[SourceFrameCursor + 1].Time <= TargetTime)
		{
			++SourceFrameCursor;
		}
		return SourceFrameCursor;
	}

	void FPIEInputReplayer::TeleportPawnToStart(APawn* Pawn)
	{
		if (!Pawn || SourceFrames.Num() == 0) return;
		const FSourceFrame& F0 = SourceFrames[0];
		Pawn->SetActorLocationAndRotation(F0.PawnLocation, F0.PawnRotation, false, nullptr, ETeleportType::ResetPhysics);
		if (AController* C = Pawn->GetController())
		{
			C->SetControlRotation(F0.PawnRotation);
		}
		UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Teleported pawn to frame 0: %s %s"),
			*F0.PawnLocation.ToString(), *F0.PawnRotation.ToString());
	}

	void FPIEInputReplayer::EjectPlayer(UWorld* PIEWorld)
	{
		if (bEjected || !PIEWorld) return;
		APlayerController* PC = (Pending.ClientId > 0)
			? UGameplayStatics::GetPlayerController(PIEWorld, Pending.ClientId)
			: PIEWorld->GetFirstPlayerController();
		if (!PC) return;
		APawn* Pawn = PC->GetPawn();
		if (!Pawn) return;

		EjectedPC = PC;
		EjectedPawn = Pawn;

		FActorSpawnParameters SpawnParams;
		SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		ASpectatorPawn* Spectator = PIEWorld->SpawnActor<ASpectatorPawn>(
			Pawn->GetActorLocation() + FVector(0, 0, 300),
			Pawn->GetActorRotation(),
			SpawnParams);
		if (Spectator)
		{
			PC->UnPossess();
			PC->Possess(Spectator);
			bEjected = true;
			UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Ejected to spectator"));
		}
	}

	void FPIEInputReplayer::RepossessPlayer()
	{
		if (!bEjected) return;
		APlayerController* PC = EjectedPC.Get();
		APawn* Pawn = EjectedPawn.Get();
		if (PC && Pawn)
		{
			APawn* Spectator = PC->GetPawn();
			PC->UnPossess();
			PC->Possess(Pawn);
			if (Spectator && Spectator->IsA<ASpectatorPawn>())
			{
				Spectator->Destroy();
			}
			UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Re-possessed original pawn"));
		}
		bEjected = false;
		EjectedPC.Reset();
		EjectedPawn.Reset();
	}

	bool FPIEInputReplayer::Arm(const FReplayerArmConfig& Cfg, FString& OutError, FString& OutMessage, bool bStartPIE)
	{
		if (VideoBusy())
		{
			OutError = TEXT("Previous FFV1 archive is still being verified");
			return false;
		}
		FSequence Sequence;
		FString RecordingDir;
		if (Cfg.bInlineSequenceProvided)
		{
			Sequence = Cfg.InlineSequence;
		}
		else
		{
			FString SequencePath = Cfg.SequencePath;
			if (SequencePath.IsEmpty())
			{
				if (Cfg.SourceRecordingId.IsEmpty())
				{
					OutError = TEXT("pie_replay_arm needs one of recording_id, sequence_path, or inline steps");
					return false;
				}

				RecordingDir = Cfg.SourceDir.IsEmpty() ? (DefaultRecordingsRoot() / Cfg.SourceRecordingId) : Cfg.SourceDir;
				SequencePath = RecordingDir / TEXT("sequence.json");
			}
			if (!LoadSequence(SequencePath, Sequence, OutError)) return false;
		}

		if (bStartPIE && !OpenReplayMap(Sequence, OutError)) return false;

		if (State == EReplayerState::Replaying || State == EReplayerState::WaitingForPawn)
		{
			ForceStop();
		}

		Pending = Cfg;
		ActiveSequence = MoveTemp(Sequence);
		SourceFrames.Reset();
		SourceFrameCursor = 0;
		CurrentSourceCSV.Reset();
		CurrentDriftPath.Reset();
		DriftFrames.Reset();
		MaxPosDriftCm = 0.f;
		MaxPosDriftFrame = 0;
		MaxVelDriftCms = 0.f;
		MaxRotDriftDeg = 0.f;
		MontageMismatches = 0;
		FirstDivergence = FDriftDivergence();
		FramesCompared = 0;
		FramesMissingInReplay = 0;
		MaxTrackedDeltas.Reset();
		SourceTrackedPaths.Reset();
		SourceActorRows.Reset();
		SourceActorIds.Reset();
		ReplayActorCache.Reset();
		ActorDriftAccum.Reset();
		FramesCaptured = 0;
		CaptureFrameCounter = 0;
		CaptureError.Reset();
		NextCaptureTimeMs = 0.0;
		bCaptureTimelineStarted = false;
		ReplayFrameCounter = 0;
		CaptureDir.Reset();
		NextStepIndex = 0;
		ExecutedSteps = 0;
		bEndPIERequested = false;
		InputEventsExecuted = 0;
		InputError.Reset();

		if (!RecordingDir.IsEmpty())
		{
			CurrentSourceCSV = RecordingDir / TEXT("recording.csv");
			if (Cfg.bRecordDrift)
			{
				CurrentDriftPath = RecordingDir / TEXT("drift.json");
			}
			FString Err;
			if (!LoadSourceFrames(CurrentSourceCSV, Err))
			{
				// Non-fatal: disable source-frame features for this replay.
				UE_LOG(LogUE_PIE_Automation, Warning, TEXT("[PIE-REP] Source frame replay disabled (%s)"), *Err);
				SourceFrames.Reset();
			}
			if (Cfg.bRecordDrift && SourceFrames.Num() > 0)
			{
				// Tracked-actor sidecar is optional and silently disabled
				// when the recording didn't write one.
				const FString JsonlPath = RecordingDir / TEXT("tracked.jsonl");
				if (FPaths::FileExists(JsonlPath))
				{
					FString JErr;
					if (!LoadTrackedActorsJSONL(JsonlPath, SourceActorRows, JErr))
					{
						UE_LOG(LogUE_PIE_Automation, Warning, TEXT("[PIE-REP] tracked.jsonl read failed: %s"), *JErr);
						SourceActorRows.Reset();
					}
					else
					{
						FManifest M;
						FString MErr;
						if (LoadManifest(RecordingDir / TEXT("manifest.json"), M, MErr))
						{
							SourceActorIds = M.TrackedActorIds;
						}
					}
				}
			}
		}
		bArmed = true;
		State = EReplayerState::Armed;
		OutMessage = FString::Printf(TEXT("Armed: source=%s steps=%d drift=%s"),
			*Pending.SourceRecordingId,
			ActiveSequence.Steps.Num(),
			SourceFrames.Num() > 0 ? TEXT("enabled") : TEXT("disabled"));

		if (GEditor && GEditor->PlayWorld)
		{
			OnBeginPIE(false);
		}
		else if (bStartPIE)
		{
			FRequestPlaySessionParams PlayParams;
			GEditor->RequestPlaySession(PlayParams);
		}
		return true;
	}

	bool FPIEInputReplayer::Disarm(FString& OutError)
	{
		if (State == EReplayerState::Replaying || State == EReplayerState::WaitingForPawn)
		{
			OutError = TEXT("Replay is in flight; pie_replay_stop to finalize.");
			return false;
		}
		bArmed = false;
		State = EReplayerState::Idle;
		return true;
	}

	void FPIEInputReplayer::ApplyFPSPin(UWorld* PIEWorld, int32 Hz)
	{
		if (!PIEWorld || !GEngine || Hz <= 0) return;
		const FString Cmd = FString::Printf(TEXT("t.MaxFPS %d"), Hz);
		GEngine->Exec(PIEWorld, *Cmd);
		UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] %s"), *Cmd);

		// Item X2: opt-in fixed timestep for stronger reproducibility.
		if (Pending.bFixedTimestep)
		{
			ApplyFixedTimestep(Hz);
		}
	}

	void FPIEInputReplayer::ApplyFixedTimestep(int32 Hz)
	{
		if (bFixedTimestepApplied || Hz <= 0) return;
		bSavedUseFixedTimestep = FApp::UseFixedTimeStep();
		bSavedFixedDeltaTime = FApp::GetFixedDeltaTime();
		FApp::SetFixedDeltaTime(1.0 / static_cast<double>(Hz));
		FApp::SetUseFixedTimeStep(true);
		bFixedTimestepApplied = true;
		UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Fixed timestep on: %.4f s (%d Hz)"), 1.0 / Hz, Hz);
	}

	void FPIEInputReplayer::RestoreFixedTimestep()
	{
		if (!bFixedTimestepApplied) return;
		FApp::SetUseFixedTimeStep(bSavedUseFixedTimestep);
		FApp::SetFixedDeltaTime(bSavedFixedDeltaTime);
		bFixedTimestepApplied = false;
		UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Fixed timestep restored"));
	}

	void FPIEInputReplayer::OnBeginPIE(bool /*bIsSimulating*/)
	{
		if (!bArmed) return;
		bArmed = false;
		FPIEFrameSampler::FConfig SC;
		SC.AxisThreshold = 0.15f;
		SC.bCapturePawnState = true;
		SC.bCaptureMontage = true;
		SC.TrackedValuePaths = SourceTrackedPaths;
		SC.ClientIndex = Pending.ClientId;
		Sampler.Reset();
		Sampler.SetConfig(SC);

		State = EReplayerState::WaitingForPawn;
		StartedAt = ISOTimestampNow();

		if (!bEndFrameBound)
		{
			OnEndFrameHandle = FCoreDelegates::OnEndFrame.AddLambda([this]()
			{
				this->OnEndFrame();
			});
			bEndFrameBound = true;
		}

		if ((Pending.CaptureFPS > 0 || Pending.CaptureFrameEvery > 0) && !ViewportCapture.IsValid())
		{
			ViewportCapture = MakeShared<FPIEViewportCapture>();
			ViewportCapture->SetOutputFormat(/*bJpeg*/false, /*Quality*/80);
			ViewportCapture->SetResolutionPercent(Pending.CaptureResolutionPercent);
			ViewportCapture->SetEnabled(true);
		}

		UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Armed → BeginPIE, waiting for pawn (%d steps)"), ActiveSequence.Steps.Num());
	}

	void FPIEInputReplayer::ExecutePendingSteps(double ElapsedMs)
	{
		while (NextStepIndex < ActiveSequence.Steps.Num())
		{
			const FStep& S = ActiveSequence.Steps[NextStepIndex];
			if (S.DelayMs > ElapsedMs) break;

			switch (S.Type)
			{
			case EStepType::Mark:
				Sampler.QueueMarker(S.Label);
				break;
			case EStepType::Console:
			{
				if (GEditor && GEditor->PlayWorld && GEngine && !S.Command.IsEmpty())
				{
					GEngine->Exec(GEditor->PlayWorld, *S.Command);
				}
				break;
			}
			case EStepType::Capture:
			{
				// Request a viewport screenshot for the next renderable frame.
				// When replaying a known recording_id we land the file next to
				// drift.json (<recording_dir>/captures/), otherwise fall back
				// to Saved/Screenshots/MCPReplay/.
				FString Dir;
				if (!CurrentDriftPath.IsEmpty())
				{
					Dir = FPaths::GetPath(CurrentDriftPath) / TEXT("captures");
				}
				else
				{
					Dir = FPaths::ProjectSavedDir() / TEXT("Screenshots") / TEXT("MCPReplay");
				}
				IFileManager::Get().MakeDirectory(*Dir, true);
				// Source-backed replays use the drift frame index so the
				// filename lines up with recording.csv. Inline-step replays
				// have no drift sampling (FramesCompared stays at 0), so
				// fall back to the step's own sequence index to avoid every
				// capture collapsing onto the same filename.
				const uint64 FrameIdx = (SourceFrames.Num() > 0)
					? static_cast<uint64>(FramesCompared)
					: static_cast<uint64>(NextStepIndex);
				const FString Safe = SanitizeCaptureName(S.CaptureName);
				const FString FullPath = Dir / FString::Printf(TEXT("%s_frame%05llu.png"), *Safe, FrameIdx);
				FScreenshotRequest::RequestScreenshot(FullPath, /*bShowUI*/false, /*bAddFilenameSuffix*/false);
				Sampler.QueueMarker(FString::Printf(TEXT("capture:%s:%s"), *Safe, *FullPath));
				UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] capture requested: %s"), *FullPath);
				break;
			}
			}
			NextStepIndex++;
			ExecutedSteps++;
		}

	}

	void FPIEInputReplayer::OnEndFrame()
	{
		if (State == EReplayerState::Replaying && FPIEInputRouter::Get().ConsumeReplayCancelRequested())
		{
			const bool bAutoStopPIE = Pending.bAutoStopPIE;
			const FReplayerFinishResult Result = ForceStop();
			UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Replay cancelled by Escape after %d input events"),
				Result.InputEventsExecuted);
			if (bAutoStopPIE && GEditor && GEditor->PlayWorld)
			{
				GEditor->RequestEndPlayMap();
			}
			return;
		}
		if (State == EReplayerState::Idle) return;
		if (State == EReplayerState::Replaying && !FPIEInputRouter::Get().GetLastError().IsEmpty())
		{
			InputError = FPIEInputRouter::Get().GetLastError();
			UE_LOG(LogUE_PIE_Automation, Error, TEXT("[PIE-REP] Raw input replay failed: %s"), *InputError);
			ForceStop();
			if (Pending.bAutoStopPIE && GEditor) GEditor->RequestEndPlayMap();
			return;
		}
		if (State == EReplayerState::Completed)
		{
			if (ViewportCapture.IsValid())
			{
				FramesCaptured = ViewportCapture->GetCapturedCount();
				CaptureError = ViewportCapture->GetLastError();
			}

			if (Pending.bAutoStopPIE && !bEndPIERequested)
			{
				const bool bCaptureDrainComplete = !ViewportCapture.IsValid()
					|| (ViewportCapture->GetPendingCount() == 0
						&& ViewportCapture->GetCompletedCount() >= static_cast<int32>(CaptureFrameCounter)
						&& CaptureError.IsEmpty());
				const bool bCaptureFailed = ViewportCapture.IsValid()
					&& ViewportCapture->GetPendingCount() == 0 && !CaptureError.IsEmpty();
				if (bCaptureDrainComplete || bCaptureFailed)
				{
					bEndPIERequested = true;
					if (bCaptureFailed)
					{
						UE_LOG(LogUE_PIE_Automation, Warning,
							TEXT("[PIE-REP] Capture failed after %d/%llu frames completed: %s"),
							ViewportCapture->GetCompletedCount(), CaptureFrameCounter, *CaptureError);
					}
					else
					{
						UE_LOG(LogUE_PIE_Automation, Log,
							TEXT("[PIE-REP] Capture drain complete (%d/%llu)"),
							FramesCaptured,
							CaptureFrameCounter);
					}
					if (GEditor)
					{
						UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Replay complete → auto-stopping PIE"));
						GEditor->RequestEndPlayMap();
					}
				}
			}
			return;
		}
		UWorld* PIEWorld = GEditor ? GEditor->PlayWorld : nullptr;
		if (!PIEWorld) return;

		if (State == EReplayerState::WaitingForPawn)
		{
			if (Sampler.AttachToPIE(PIEWorld))
			{
				if (Pending.bApplyRngSeed)
				{
					FMath::RandInit(static_cast<int32>(ActiveSequence.RngSeed));
				}
				const int32 Hz = (Pending.PinFPS == 0)
					? 0
					: (Pending.PinFPS > 0 ? Pending.PinFPS : ActiveSequence.SampleHz);
				ApplyFPSPin(PIEWorld, Hz);

				APlayerController* PC = (Pending.ClientId > 0)
					? UGameplayStatics::GetPlayerController(PIEWorld, Pending.ClientId)
					: PIEWorld->GetFirstPlayerController();
				if (PC)
				{
					APawn* Pawn = PC->GetPawn();
					if (Pawn)
					{
						TeleportPawnToStart(Pawn);
					}
				}

				if (Pending.bEject)
				{
					EjectPlayer(PIEWorld);
				}

				if (Pending.TimeScale != 1.0f)
				{
					AWorldSettings* WS = PIEWorld->GetWorldSettings();
					if (WS)
					{
						WS->MaxGlobalTimeDilation = FMath::Max(WS->MaxGlobalTimeDilation, 1000.f);
						WS->MinGlobalTimeDilation = FMath::Min(WS->MinGlobalTimeDilation, 0.0001f);
						UGameplayStatics::SetGlobalTimeDilation(PIEWorld, Pending.TimeScale);
						UE_LOG(LogUE_PIE_Automation, Log, TEXT("[PIE-REP] Time scale: %.2f"), Pending.TimeScale);
					}
				}

				const double SettleSeconds = FMath::Max(0, Pending.SettleMs >= 0 ? Pending.SettleMs : ActiveSequence.SettleMs) / 1000.0;
				if (!FPIEInputRouter::Get().BeginReplay(ActiveSequence, Pending.ClientId, SettleSeconds, Pending.bMonitor, InputError))
				{
					UE_LOG(LogUE_PIE_Automation, Error, TEXT("[PIE-REP] Raw input replay failed: %s"), *InputError);
				}
				State = EReplayerState::Replaying;
				SourceFrameCursor = 0;
			}
			return;
		}

		if (State == EReplayerState::Replaying)
		{
			if (!Sampler.AttachToPIE(PIEWorld)) return;
			const double TimelineElapsedMs = FPIEInputRouter::Get().GetElapsedSeconds() * 1000.0;
			const int32 InputFrame = FPIEInputRouter::Get().GetReplayFrame();
			if (InputFrame == 0 || static_cast<uint64>(InputFrame) == ReplayFrameCounter) return;
			ReplayFrameCounter = InputFrame;
			const bool bSourceTimelineDone = FPIEInputRouter::Get().IsReplayComplete();
			const uint64 ReplayFrame = SourceFrames.IsEmpty() ? InputFrame - 1 : FindSourceFrameForTimeline(TimelineElapsedMs);
			if (!Pending.bMonitor)
			{
				InputEventsExecuted = FPIEInputRouter::Get().GetExecutedEventCount();
				ExecutePendingSteps(TimelineElapsedMs + (bSourceTimelineDone ? 0.5 : 0.0));
			}

			// Viewport capture is scheduled from the replay timeline. CaptureFPS is
			// preferred; CaptureFrameEvery remains as a legacy frame-index fallback.
			if ((Pending.CaptureFPS > 0 || Pending.CaptureFrameEvery > 0) && ViewportCapture.IsValid())
			{
				if (CaptureDir.IsEmpty())
				{
					if (!CurrentDriftPath.IsEmpty())
					{
						CaptureDir = FPaths::GetPath(CurrentDriftPath) / TEXT("frames");
					}
					else
					{
						CaptureDir = FPaths::ProjectSavedDir() / TEXT("Screenshots") / TEXT("MCPReplay");
					}
					TArray<FString> OldFrames;
					IFileManager::Get().FindFiles(OldFrames, *(CaptureDir / TEXT("frame_*.png")), true, false);
					for (const FString& OldFrame : OldFrames)
					{
						IFileManager::Get().Delete(*(CaptureDir / OldFrame), false, true, true);
					}
					IFileManager::Get().MakeDirectory(*CaptureDir, true);
				}
				FramesCaptured = ViewportCapture->GetCapturedCount();
				bool bShouldCapture = false;
				if (Pending.CaptureFPS > 0)
				{
					const double IntervalMs = 1000.0 / static_cast<double>(Pending.CaptureFPS);
					if (!bCaptureTimelineStarted)
					{
						bCaptureTimelineStarted = true;
						NextCaptureTimeMs = 0.0;
					}
					if (TimelineElapsedMs + 0.001 >= NextCaptureTimeMs)
					{
						bShouldCapture = true;
						do
						{
							NextCaptureTimeMs += IntervalMs;
						} while (NextCaptureTimeMs <= TimelineElapsedMs);
					}
				}
				else if ((ReplayFrame % static_cast<uint64>(Pending.CaptureFrameEvery)) == 0)
				{
					bShouldCapture = true;
				}

				if (bShouldCapture)
				{
					const uint64 FrameIdx = CaptureFrameCounter;
					const FString FullPath = CaptureDir / FString::Printf(TEXT("frame_%05llu.png"), FrameIdx);
					// Backpressure keeps capture cadence intact when PNG encoding falls behind.
					if (ViewportCapture->RequestCapture(FullPath))
					{
						++CaptureFrameCounter;
					}
					else
					{
						CaptureError = ViewportCapture->GetLastError();
					}
				}
			}

			// Drift sampling: sample current pawn state + compare to source by
			// frame index since attach.
			if (Pending.bRecordDrift && SourceFrames.Num() > 0)
			{
				if (ReplayFrame < static_cast<uint64>(SourceFrames.Num()))
				{
					FCSVRow Row = Sampler.SampleFrame(PIEWorld, ReplayFrame, TimelineElapsedMs / 1000.0, PIEWorld->GetDeltaSeconds());
					const FSourceFrame& Src = SourceFrames[static_cast<int32>(ReplayFrame)];
					FDriftFrameEntry E;
					E.Frame = ReplayFrame;
					E.PositionDeltaCm = static_cast<float>((Row.PawnLocation - Src.PawnLocation).Size());
					E.VelocityDeltaCms = static_cast<float>((Row.PawnVelocity - Src.PawnVelocity).Size());
					E.RotationDeltaDeg = static_cast<float>(FMath::Abs((Row.PawnRotation - Src.PawnRotation).Euler().Size()));
					if (E.PositionDeltaCm > MaxPosDriftCm) { MaxPosDriftCm = E.PositionDeltaCm; MaxPosDriftFrame = ReplayFrame; }
					if (E.VelocityDeltaCms > MaxVelDriftCms) MaxVelDriftCms = E.VelocityDeltaCms;
					if (E.RotationDeltaDeg > MaxRotDriftDeg) MaxRotDriftDeg = E.RotationDeltaDeg;
					if (Row.MontageSection != Src.MontageSection) MontageMismatches++;

					// Tracked-value drift: walk every path present in the source
					// row and accumulate max |delta|. Per-path threshold falls
					// back to ThrTrackedDefault; <= 0 disables tripping the
					// over-threshold list from tracked values.
					bool bTrackedOver = false;
					for (const TPair<FString, double>& KV : Src.TrackedValues)
					{
						const double* Cur = Row.TrackedValues.Find(KV.Key);
						const double Delta = FMath::Abs((Cur ? *Cur : 0.0) - KV.Value);
						const float DeltaF = static_cast<float>(Delta);
						float& Max = MaxTrackedDeltas.FindOrAdd(KV.Key, 0.f);
						if (DeltaF > Max) Max = DeltaF;
						const float* PerPath = Pending.TrackedThresholds.Find(KV.Key);
						const float Thr = PerPath ? *PerPath : Pending.ThrTrackedDefault;
						if (Thr > 0.f && DeltaF > Thr)
						{
							bTrackedOver = true;
						}
					}

					if (E.PositionDeltaCm > Pending.ThrPosCm ||
					    E.VelocityDeltaCms > Pending.ThrVelCms ||
					    E.RotationDeltaDeg > Pending.ThrRotDeg ||
					    bTrackedOver)
					{
						DriftFrames.Add(E);

						// First divergence (item 1c): pick the channel that crossed
						// by the largest ratio on this, the earliest, over-threshold
						// frame. Retain the exact source/replay scalars.
						if (!FirstDivergence.bFound)
						{
							const double PosR = (Pending.ThrPosCm > 0.f) ? E.PositionDeltaCm / Pending.ThrPosCm : 0.0;
							const double VelR = (Pending.ThrVelCms > 0.f) ? E.VelocityDeltaCms / Pending.ThrVelCms : 0.0;
							const double RotR = (Pending.ThrRotDeg > 0.f) ? E.RotationDeltaDeg / Pending.ThrRotDeg : 0.0;

							FDriftDivergence& Fd = FirstDivergence;
							Fd.bFound = true;
							Fd.Frame = ReplayFrame;
							Fd.Time = (ActiveSequence.SampleHz > 0)
								? static_cast<double>(ReplayFrame) / ActiveSequence.SampleHz
								: 0.0;

							if (VelR >= PosR && VelR >= RotR && VelR > 0.0)
							{
								Fd.Channel = TEXT("velocity");
								Fd.Delta = E.VelocityDeltaCms;
								Fd.Threshold = Pending.ThrVelCms;
								Fd.SourceValue = Src.PawnVelocity.Size();
								Fd.ReplayValue = Row.PawnVelocity.Size();
							}
							else if (RotR >= PosR && RotR > 0.0)
							{
								Fd.Channel = TEXT("rotation");
								Fd.Delta = E.RotationDeltaDeg;
								Fd.Threshold = Pending.ThrRotDeg;
								Fd.SourceValue = Src.PawnRotation.Euler().Size();
								Fd.ReplayValue = Row.PawnRotation.Euler().Size();
							}
							else if (PosR > 0.0)
							{
								Fd.Channel = TEXT("position");
								Fd.Delta = E.PositionDeltaCm;
								Fd.Threshold = Pending.ThrPosCm;
								Fd.SourceValue = Src.PawnLocation.Size();
								Fd.ReplayValue = Row.PawnLocation.Size();
							}
							else
							{
								// A tracked reflection value crossed first.
								Fd.Channel = TEXT("tracked");
								double BestRatio = 0.0;
								for (const TPair<FString, double>& KV : Src.TrackedValues)
								{
									const double* Cur = Row.TrackedValues.Find(KV.Key);
									const double Dl = FMath::Abs((Cur ? *Cur : 0.0) - KV.Value);
									const float* PerPath = Pending.TrackedThresholds.Find(KV.Key);
									const float Thr = PerPath ? *PerPath : Pending.ThrTrackedDefault;
									if (Thr > 0.f && Dl > Thr && (Dl / Thr) > BestRatio)
									{
										BestRatio = Dl / Thr;
										Fd.Channel = KV.Key;
										Fd.Delta = Dl;
										Fd.Threshold = Thr;
										Fd.SourceValue = KV.Value;
										Fd.ReplayValue = Cur ? *Cur : 0.0;
									}
								}
							}
						}
					}

					// Per-tracked-actor drift: walk the same frame index in
					// the source tracked.jsonl, re-resolve each id in the
					// replay world, and accumulate max |delta| per id.
					if (SourceActorRows.Num() > 0 && static_cast<int32>(ReplayFrame) < SourceActorRows.Num())
					{
						const FTrackedActorRow& SrcRow = SourceActorRows[static_cast<int32>(ReplayFrame)];
						for (const TPair<FString, FActorState>& KV : SrcRow.Actors)
						{
							FActorDrift& Acc = ActorDriftAccum.FindOrAdd(KV.Key);
							if (!KV.Value.bResolved)
							{
								Acc.FramesUnresolvedInSource++;
								continue;
							}
							AActor* A = nullptr;
							if (TWeakObjectPtr<AActor>* Cached = ReplayActorCache.Find(KV.Key))
							{
								A = Cached->Get();
							}
							if (!A)
							{
								A = FindActorById(PIEWorld, KV.Key);
								if (A) ReplayActorCache.Add(KV.Key, A);
							}
							if (!A)
							{
								Acc.FramesUnresolvedInReplay++;
								continue;
							}
							const float DPos = static_cast<float>((A->GetActorLocation() - KV.Value.Location).Size());
							const float DVel = static_cast<float>((A->GetVelocity() - KV.Value.Velocity).Size());
							const float DRot = static_cast<float>(FMath::Abs((A->GetActorRotation() - KV.Value.Rotation).Euler().Size()));
							if (DPos > Acc.MaxPositionCm) Acc.MaxPositionCm = DPos;
							if (DVel > Acc.MaxVelocityCms) Acc.MaxVelocityCms = DVel;
							if (DRot > Acc.MaxRotationDeg) Acc.MaxRotationDeg = DRot;
						}
					}
					FramesCompared++;
				}
				// ReplayFrameCounter can run a few extra fixed ticks because the
				// source CSV's first/last timestamps are not guaranteed to land on
				// the replay tick grid. Those are extra replay ticks, not missing
				// source frames, so do not report them as replay omissions.
			}

			// Complete when all steps/holds are done and the replay clock has
			// reached the last recorded source timestamp. ReplayFrameCounter is
			// an execution counter, not a time axis, so it cannot define the end
			// when source rows have irregular timestamps.
			const bool bStepsDone = Pending.bMonitor || NextStepIndex >= ActiveSequence.Steps.Num();
			const bool bInputEventsDone = Pending.bMonitor || !InputError.IsEmpty()
				|| InputEventsExecuted >= ActiveSequence.InputEvents.Num();
			if (bStepsDone && bInputEventsDone)
			{
				if (bSourceTimelineDone)
				{
					State = EReplayerState::Completed;
					InputEventsExecuted = FPIEInputRouter::Get().EndReplay();
					if (InputError.IsEmpty()) InputError = FPIEInputRouter::Get().GetLastError();
				}
			}
		}
	}

	void FPIEInputReplayer::OnEndPIE(bool /*bIsSimulating*/)
	{
		if (State == EReplayerState::Idle) return;
		FinaliseCurrent();
	}

	FReplayerFinishResult FPIEInputReplayer::FinaliseCurrent()
	{
		FReplayerFinishResult R;
		if (State == EReplayerState::Idle)
		{
			R.Error = TEXT("Not replaying");
			return R;
		}

		InputEventsExecuted = FPIEInputRouter::Get().EndReplay();
		if (InputError.IsEmpty()) InputError = FPIEInputRouter::Get().GetLastError();

		R.bSuccess = true;
		R.ExecutedSteps = ExecutedSteps;
		R.InputEventsExecuted = InputEventsExecuted;
		R.InputError = InputError;
		if (!InputError.IsEmpty())
		{
			R.bSuccess = false;
			R.Error = InputError;
		}
		R.FramesCaptured = FramesCaptured;
		R.CaptureDir = CaptureDir;
		R.CaptureError = CaptureError;

		// Write drift.json when we had source frames to compare against.
		if (SourceFrames.Num() > 0 && !CurrentDriftPath.IsEmpty())
		{
			FDriftReport D;
			D.SourceRecordingId = Pending.SourceRecordingId.IsEmpty() ? ActiveSequence.SourceRecordingId : Pending.SourceRecordingId;
			D.ReplayStartedAt = StartedAt;
			D.FramesCompared = FramesCompared;
			D.FramesMissingInReplay = FramesMissingInReplay;
			D.MaxPositionDriftCm = MaxPosDriftCm;
			D.MaxPositionDriftFrame = MaxPosDriftFrame;
			D.MaxVelocityDriftCms = MaxVelDriftCms;
			D.MaxRotationDriftDeg = MaxRotDriftDeg;
			D.MontageSectionMismatches = MontageMismatches;
			D.TrackedValueMaxDeltas = MaxTrackedDeltas;
			D.ActorDrift = ActorDriftAccum;
			D.FramesOverThreshold = DriftFrames;

			// Item 1c: synthesise the lead the agent reads instead of the CSV.
			D.Summary.bValid = true;
			D.Summary.First = FirstDivergence;
			{
				TArray<TPair<FString, float>> Top;
				Top.Add(TPair<FString, float>(TEXT("position_cm"), MaxPosDriftCm));
				Top.Add(TPair<FString, float>(TEXT("velocity_cms"), MaxVelDriftCms));
				Top.Add(TPair<FString, float>(TEXT("rotation_deg"), MaxRotDriftDeg));
				for (const TPair<FString, float>& KV : MaxTrackedDeltas)
				{
					Top.Add(KV);
				}
				Top.Sort([](const TPair<FString, float>& A, const TPair<FString, float>& B) { return A.Value > B.Value; });
				if (Top.Num() > 5) Top.SetNum(5);
				D.Summary.TopChannels = MoveTemp(Top);
			}
			{
				FPIESessionLog& SLog = FPIESessionLog::Get();
				D.Summary.SessionDir = SLog.GetLastDir();
				const TSharedPtr<FJsonObject> ES = SLog.BuildErrorSummary(ELogVerbosity::Warning);
				if (ES.IsValid())
				{
					int32 EC = 0, WC = 0;
					ES->TryGetNumberField(TEXT("error_count"), EC);
					ES->TryGetNumberField(TEXT("warning_count"), WC);
					D.Summary.ErrorsDuringRun = EC;
					D.Summary.WarningsDuringRun = WC;
					const TArray<TSharedPtr<FJsonValue>>* Issues = nullptr;
					if (ES->TryGetArrayField(TEXT("issues"), Issues) && Issues && Issues->Num() > 0)
					{
						const TSharedPtr<FJsonObject>& I0 = (*Issues)[0]->AsObject();
						if (I0.IsValid())
						{
							I0->TryGetStringField(TEXT("message"), D.Summary.TopError);
							double FF = 0;
							I0->TryGetNumberField(TEXT("first_frame"), FF);
							D.Summary.TopErrorFrame = static_cast<uint64>(FF);
						}
					}
				}
			}

			FString Err;
			if (SaveDrift(CurrentDriftPath, D, Err))
			{
				R.DriftReportPath = CurrentDriftPath;
				R.Drift = D;
			}
			else
			{
				UE_LOG(LogUE_PIE_Automation, Warning, TEXT("[PIE-REP] drift write failed: %s"), *Err);
			}
		}

		RepossessPlayer();
		RestoreFixedTimestep();
		if (ViewportCapture.IsValid())
		{
			ViewportCapture->SetEnabled(false);
			FramesCaptured = ViewportCapture->GetCapturedCount();
			R.FramesCaptured = FramesCaptured;
			R.CaptureFramesCompleted = ViewportCapture->GetCompletedCount();
			R.CaptureFramesDropped = ViewportCapture->GetDroppedCount();
			R.CaptureError = ViewportCapture->GetLastError();
			ViewportCapture.Reset();
		}
		if (!R.CaptureError.IsEmpty())
		{
			R.bSuccess = false;
			if (R.Error.IsEmpty()) R.Error = R.CaptureError;
		}

		if (!CaptureDir.IsEmpty() && FramesCaptured > 0)
		{
			TArray<FString> Frames;
			IFileManager::Get().FindFiles(Frames, *(CaptureDir / TEXT("frame_*.png")), true, false);
			Frames.Sort();
			for (FString& F : Frames) { F = CaptureDir / F; }

			if (Frames.Num() > 0)
			{
				R.FrameDir = CaptureDir;
				R.FrameCount = Frames.Num();

				const FString RecordingDir = FPaths::GetPath(CaptureDir);
				const FString CapturesDir = RecordingDir / TEXT("captures");
				IFileManager::Get().MakeDirectory(*CapturesDir, true);
				const FString Stamp = FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S"));

				// Always compose a labeled contact sheet: one JPEG the agent can
				// read at a glance. Labels carry the frame index so a divergence
				// frame can be located visually. The source frames remain as PNGs;
				// no animated format is generated here.
				TArray<FString> Labels;
				Labels.Reserve(Frames.Num());
				for (int32 i = 0; i < Frames.Num(); ++i)
				{
					Labels.Add(FString::Printf(TEXT("F%d"), i));
				}
				const FString SheetPath = CapturesDir / FString::Printf(TEXT("contact_%s.jpg"), *Stamp);
				FContactSheetParams CP;
				CP.CellWidth = 300;
				CP.MaxCells = 25;
				if (ComposeContactSheet(Frames, SheetPath, CP, &Labels))
				{
					R.ContactSheetPath = SheetPath;
				}

			}
		}

		if (!CaptureDir.IsEmpty() && R.FrameCount > 0 && R.CaptureError.IsEmpty()
			&& R.FrameCount == R.CaptureFramesCompleted && R.CaptureFramesDropped == 0
			&& !FPaths::FileExists(FPaths::GetPath(CaptureDir) / TEXT(".capture-active")))
		{
			ArchiveVideo(CaptureDir, R.FrameCount, Pending.CaptureFPS > 0 ? Pending.CaptureFPS : DefaultCaptureFPS);
		}
		if (bEndFrameBound && OnEndFrameHandle.IsValid())
		{
			FCoreDelegates::OnEndFrame.Remove(OnEndFrameHandle);
			OnEndFrameHandle.Reset();
			bEndFrameBound = false;
		}
		State = EReplayerState::Idle;
		bEndPIERequested = false;
		// Retain the outcome so a poller (replay_status) can read the drift
		// report after we have dropped back to Idle.
		LastFinish = R;
		bHasLastFinish = true;
		return R;
	}

	FReplayerFinishResult FPIEInputReplayer::ForceStop()
	{
		return FinaliseCurrent();
	}

	FReplayerStatus FPIEInputReplayer::GetStatus() const
	{
		FReplayerStatus S;
		S.State = State;
		S.SourceRecordingId = Pending.SourceRecordingId;
		S.CurrentStep = NextStepIndex;
		S.TotalSteps = ActiveSequence.Steps.Num();
		S.ElapsedSeconds = 0.0;
		if (State == EReplayerState::Replaying || State == EReplayerState::Completed)
		{
			S.ElapsedSeconds = FPIEInputRouter::Get().GetElapsedSeconds();
		}
		S.MaxPositionDriftCm = MaxPosDriftCm;
		S.MaxVelocityDriftCms = MaxVelDriftCms;
		S.FramesCaptured = FramesCaptured;
		S.CaptureError = CaptureError;
		if (State != EReplayerState::Idle && ViewportCapture.IsValid())
		{
			S.CaptureFramesCompleted = ViewportCapture->GetCompletedCount();
			S.CaptureFramesPending = ViewportCapture->GetPendingCount();
			S.CaptureFramesDropped = ViewportCapture->GetDroppedCount();
		}
		else if (State == EReplayerState::Idle && bHasLastFinish)
		{
			S.CaptureFramesCompleted = LastFinish.CaptureFramesCompleted;
			S.CaptureFramesDropped = LastFinish.CaptureFramesDropped;
			S.CaptureError = LastFinish.CaptureError;
		}
		S.InputEventsExecuted = InputEventsExecuted;
		S.InputError = InputError;
		S.bPIEActive = (GEditor && GEditor->PlayWorld != nullptr);
		if (bHasLastFinish)
		{
			S.bHasLastResult = true;
			S.LastInputEventsExecuted = LastFinish.InputEventsExecuted;
			S.LastInputError = LastFinish.InputError;
			S.LastDriftReportPath = LastFinish.DriftReportPath;
			S.LastMaxPositionDriftCm = LastFinish.Drift.MaxPositionDriftCm;
			S.LastMaxVelocityDriftCms = LastFinish.Drift.MaxVelocityDriftCms;
			S.LastFramesCompared = LastFinish.Drift.FramesCompared;
			S.LastFrameDir = LastFinish.FrameDir;
			S.LastFrameCount = LastFinish.FrameCount;
			S.LastContactSheetPath = LastFinish.ContactSheetPath;
		}
		return S;
	}

	FLiveReplaySnapshot FPIEInputReplayer::GetLiveSnapshot() const
	{
		FLiveReplaySnapshot S;
		S.State = State;
		S.SourceRecordingId = Pending.SourceRecordingId;
		S.CurrentStep = NextStepIndex;
		S.TotalSteps = ActiveSequence.Steps.Num();
		S.FramesCompared = FramesCompared;
		S.MaxPositionDriftCm = MaxPosDriftCm;
		S.MaxVelocityDriftCms = MaxVelDriftCms;
		S.MaxRotationDriftDeg = MaxRotDriftDeg;
		S.MontageMismatches = MontageMismatches;
		S.MaxTrackedDeltas = MaxTrackedDeltas;
		if (State == EReplayerState::Replaying || State == EReplayerState::Completed)
		{
			S.ElapsedSeconds = FPIEInputRouter::Get().GetElapsedSeconds();
		}
		return S;
	}
}
