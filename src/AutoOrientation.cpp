#include "AutoOrientation.h"

#include <atomic>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include <pthread.h>

#if HAVE_AUTO_ORIENTATION
#include <gio/gio.h>
#endif

#include "log.hpp"
#include "Utils/Defer.h"

void nudge_steamcompmgr( void );

namespace gamescope
{
namespace
{
	LogScope g_AutoOrientationLog( "auto_orientation" );

	std::atomic<bool> g_bAutoOrientationEnabled{ false };
	std::atomic<bool> g_bAutoOrientationThreadRun{ false };
	std::atomic<int> g_nPendingOrientation{ -1 };
	std::atomic<int> g_nLastOrientation{ -1 };
	std::thread g_AutoOrientationThread;

	static void PublishOrientation( GamescopePanelOrientation eOrientation )
	{
		g_nLastOrientation.store( int( eOrientation ), std::memory_order_release );
		if ( !IsAutoOrientationEnabled() )
			return;

		g_nPendingOrientation.store( int( eOrientation ), std::memory_order_release );
		nudge_steamcompmgr();
	}

	static std::optional<GamescopePanelOrientation> ParseOrientation( const char *pszOrientation )
	{
		if ( !pszOrientation )
			return std::nullopt;

		const std::string_view svOrientation{ pszOrientation };
		if ( svOrientation == "normal" )
			return GAMESCOPE_PANEL_ORIENTATION_0;
		if ( svOrientation == "bottom-up" )
			return GAMESCOPE_PANEL_ORIENTATION_180;
		if ( svOrientation == "left-up" )
			return GAMESCOPE_PANEL_ORIENTATION_90;
		if ( svOrientation == "right-up" )
			return GAMESCOPE_PANEL_ORIENTATION_270;

		return std::nullopt;
	}
}

void SetAutoOrientationEnabled( bool bEnabled )
{
	g_bAutoOrientationEnabled.store( bEnabled, std::memory_order_release );
	if ( !bEnabled )
		g_nPendingOrientation.store( -1, std::memory_order_release );
}

bool IsAutoOrientationEnabled()
{
	return g_bAutoOrientationEnabled.load( std::memory_order_acquire );
}

bool IsAutoOrientationStarted()
{
	return g_bAutoOrientationThreadRun.load( std::memory_order_acquire );
}

bool ToggleAutoOrientationEnabled()
{
	const bool bEnabled = !IsAutoOrientationEnabled();
	SetAutoOrientationEnabled( bEnabled );

	if ( bEnabled )
	{
		int nOrientation = g_nLastOrientation.load( std::memory_order_acquire );
		if ( nOrientation >= 0 )
			PublishOrientation( GamescopePanelOrientation( nOrientation ) );
	}

	return bEnabled;
}

std::optional<GamescopePanelOrientation> ConsumePendingAutoOrientation()
{
	if ( !IsAutoOrientationEnabled() )
	{
		g_nPendingOrientation.store( -1, std::memory_order_release );
		return std::nullopt;
	}

	int nOrientation = g_nPendingOrientation.exchange( -1, std::memory_order_acq_rel );
	if ( nOrientation < 0 )
		return std::nullopt;

	return GamescopePanelOrientation( nOrientation );
}

#if HAVE_AUTO_ORIENTATION

namespace
{
	static constexpr const char *k_szSensorProxyName = "net.hadess.SensorProxy";
	static constexpr const char *k_szSensorProxyPath = "/net/hadess/SensorProxy";
	static constexpr const char *k_szSensorProxyInterface = "net.hadess.SensorProxy";
	static constexpr int k_nSensorProxyDBusTimeoutMs = 5000;
	static GMainContext *g_pOrientationContext = nullptr;
	static guint g_uOrientationDebounceSource = 0;

	static bool CallSensorProxyMethod( GDBusProxy *pProxy, const char *pszMethod )
	{
		GError *pError = nullptr;
		GVariant *pResult = g_dbus_proxy_call_sync(
			pProxy,
			pszMethod,
			nullptr,
			G_DBUS_CALL_FLAGS_NONE,
			k_nSensorProxyDBusTimeoutMs,
			nullptr,
			&pError );

		if ( !pResult )
		{
			g_AutoOrientationLog.warnf( "%s failed: %s", pszMethod, pError ? pError->message : "unknown error" );
			if ( pError )
				g_error_free( pError );
			return false;
		}

		g_variant_unref( pResult );
		return true;
	}

	static void ReadAndPublishOrientation( GDBusProxy *pProxy )
	{
		GVariant *pValue = g_dbus_proxy_get_cached_property( pProxy, "AccelerometerOrientation" );
		if ( !pValue )
			return;

		const char *pszOrientation = g_variant_get_string( pValue, nullptr );
		std::optional<GamescopePanelOrientation> oOrientation = ParseOrientation( pszOrientation );
		if ( oOrientation )
		{
			g_AutoOrientationLog.infof( "sensor orientation: %s", pszOrientation );
			PublishOrientation( *oOrientation );
		}
		else
		{
			g_AutoOrientationLog.warnf( "unknown sensor orientation: %s", pszOrientation ? pszOrientation : "(null)" );
		}

		g_variant_unref( pValue );
	}

	static gboolean OnOrientationDebounceTick( gpointer pUserData )
	{
		g_uOrientationDebounceSource = 0;
		ReadAndPublishOrientation( static_cast<GDBusProxy *>( pUserData ) );
		return G_SOURCE_REMOVE;
	}

	static void QueueOrientationRead( GDBusProxy *pProxy )
	{
		if ( g_uOrientationDebounceSource )
			g_source_remove( g_uOrientationDebounceSource );

		GSource *pSource = g_timeout_source_new( 250 );
		g_source_set_priority( pSource, G_PRIORITY_DEFAULT );
		g_source_set_callback( pSource, OnOrientationDebounceTick, g_object_ref( pProxy ), g_object_unref );
		g_uOrientationDebounceSource = g_source_attach( pSource, g_pOrientationContext );
		g_source_unref( pSource );
	}

	static void OnPropertiesChanged( GDBusProxy *pProxy, GVariant *pChangedProperties, const char *const *ppszInvalidatedProperties, gpointer pUserData )
	{
		GVariant *pOrientation = g_variant_lookup_value( pChangedProperties, "AccelerometerOrientation", nullptr );
		if ( pOrientation )
		{
			g_variant_unref( pOrientation );
			QueueOrientationRead( pProxy );
		}
	}

	static gboolean OnMainLoopTick( gpointer pUserData )
	{
		if ( g_bAutoOrientationThreadRun.load( std::memory_order_acquire ) )
			return G_SOURCE_CONTINUE;

		g_main_loop_quit( static_cast<GMainLoop *>( pUserData ) );
		return G_SOURCE_REMOVE;
	}

	static void AutoOrientationThreadMain()
	{
		pthread_setname_np( pthread_self(), "gamescope-orient" );
		defer( g_bAutoOrientationThreadRun.store( false, std::memory_order_release ) );

		GMainContext *pContext = g_main_context_new();
		g_pOrientationContext = pContext;
		g_main_context_push_thread_default( pContext );
		defer( g_main_context_pop_thread_default( pContext ); g_pOrientationContext = nullptr; g_main_context_unref( pContext ) );

		GError *pError = nullptr;
		GDBusProxy *pProxy = g_dbus_proxy_new_for_bus_sync(
			G_BUS_TYPE_SYSTEM,
			G_DBUS_PROXY_FLAGS_NONE,
			nullptr,
			k_szSensorProxyName,
			k_szSensorProxyPath,
			k_szSensorProxyInterface,
			nullptr,
			&pError );

		if ( !pProxy )
		{
			g_AutoOrientationLog.warnf( "failed to connect to iio-sensor-proxy: %s", pError ? pError->message : "unknown error" );
			if ( pError )
				g_error_free( pError );
			return;
		}

		GVariant *pHasAccelerometer = g_dbus_proxy_get_cached_property( pProxy, "HasAccelerometer" );
		bool bHasAccelerometer = pHasAccelerometer && g_variant_get_boolean( pHasAccelerometer );
		if ( pHasAccelerometer )
			g_variant_unref( pHasAccelerometer );

		if ( !bHasAccelerometer )
		{
			g_AutoOrientationLog.warnf( "iio-sensor-proxy reports no accelerometer" );
			g_object_unref( pProxy );
			return;
		}

		if ( !CallSensorProxyMethod( pProxy, "ClaimAccelerometer" ) )
		{
			g_object_unref( pProxy );
			return;
		}

		ReadAndPublishOrientation( pProxy );

		GMainLoop *pLoop = g_main_loop_new( pContext, false );
		g_signal_connect( pProxy, "g-properties-changed", G_CALLBACK( OnPropertiesChanged ), nullptr );

		GSource *pStopSource = g_timeout_source_new_seconds( 1 );
		g_source_set_callback( pStopSource, OnMainLoopTick, pLoop, nullptr );
		g_source_attach( pStopSource, pContext );
		g_source_unref( pStopSource );

		g_AutoOrientationLog.infof( "auto orientation enabled using iio-sensor-proxy" );
		g_main_loop_run( pLoop );
		g_main_loop_unref( pLoop );

		if ( g_uOrientationDebounceSource )
		{
			g_source_remove( g_uOrientationDebounceSource );
			g_uOrientationDebounceSource = 0;
		}

		CallSensorProxyMethod( pProxy, "ReleaseAccelerometer" );
		g_object_unref( pProxy );
	}
}

void StartAutoOrientation()
{
	if ( !IsAutoOrientationEnabled() )
		return;

	if ( g_bAutoOrientationThreadRun.exchange( true, std::memory_order_acq_rel ) )
		return;

	g_AutoOrientationThread = std::thread( AutoOrientationThreadMain );
}

#else

void StartAutoOrientation()
{
	if ( IsAutoOrientationEnabled() )
		g_AutoOrientationLog.warnf( "--auto-orientation requested, but Gamescope was built without iio-sensor-proxy support" );
}

#endif

void StopAutoOrientation()
{
	g_bAutoOrientationThreadRun.store( false, std::memory_order_release );

	if ( g_AutoOrientationThread.joinable() )
		g_AutoOrientationThread.join();
}

}
