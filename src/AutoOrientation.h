#pragma once

#include <optional>

#include "gamescope_shared.h"

namespace gamescope
{
	void SetAutoOrientationEnabled( bool bEnabled );
	bool IsAutoOrientationEnabled();
	bool IsAutoOrientationStarted();
	bool ToggleAutoOrientationEnabled();

	void StartAutoOrientation();
	void StopAutoOrientation();

	std::optional<GamescopePanelOrientation> ConsumePendingAutoOrientation();
}
