#pragma once

#include "Controls.h"
#include "Optics.h"
#include "PassBuffer.h"

#include <FFGLSDK.h>
// After FFGLSDK.h, which is where FFUInt32 comes from.
#include "StoatworksAboutParams.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace pinhole
{

/// The harness's negative controls that reach the shaders or the plugin's
/// own bookkeeping. All off in the plugin.
struct PluginHooks
{
	int alphaModel     = 0;    ///< 1 the clip's alpha passed through
	int alphaIn        = 0;    ///< 1 the clip's colour taken as straight (weighted by alpha twice); 2 not weighted by its alpha
	double cosPower    = 4.0;  ///< the falloff's power of cos
	bool edgeSwapped   = false;///< Mirror draws Black and Black Mirror
	bool edgeClamped   = false;///< Mirror repeats the edge pixel instead of reflecting
	int dropLevel      = -1;   ///< this pyramid level's ring left out (0 the core)
	bool staleOnResize = false;///< the taps not rebuilt when the raster changes
	bool mirrorView    = false;///< Obscura mirrors instead of turning
	bool leakGLState   = false;///< the host's GL state not put back
	bool coarseUnscaled = false;///< the governor's coarse raster blurred with the host's pixel, not its own
	optics::Hooks optics;
};

/**
    The governor: the whole chain on a coarse raster when it is too slow for
    the frame. Every frame gathers about 320 taps a pixel; a GPU does that at
    4K in under 20 ms, but Apple's software renderer took 6 s a frame at
    720p, and a software renderer inside Arena stalls the whole host (REST
    included). The clip is box-averaged Factor x Factor, the pyramid and the
    kernel are built for that raster (the screen is still 24 mm tall), and
    the final pass samples the coarse picture bilinearly at every pixel of
    the host's: the falloff, the exposure and Mix stay per pixel.

    The clock is GL_TIME_ELAPSED around the plugin's passes, read back only
    when the GPU says it is ready, never waited for. A software renderer
    starts at the coarsest factor. Over the budget the factor goes up at once;
    it comes down only when the measured cost says a finer one fits with room
    to spare, so it does not hunt. At Factor 1 (any GPU at 1080p, an M4 Max at
    4K) the chain is the plugin's, bit for bit.
*/
namespace governor
{
/// ms of GPU time a frame the plugin may take before it coarsens: past 25 fps
/// from this effect alone, a show is already stuttering.
constexpr double kBudgetMs = 40.0;
constexpr int kMaxFactor   = 16;
/// The coarse raster keeps at least this many rows.
constexpr int kMinCoarseRows = 60;
int MaxFactor( int height );
/// The factor for the next frame from the cost a coarse pixel took at the
/// current one (`msPerPixel` x W H / f^2 is a frame at f).
int Factor( int current, double msPerPixel, int width, int height );
bool IsSoftwareRenderer( const char* renderer );
} // namespace governor

/**
    The plugin, `SW Pinhole`: the clip is the scene's geometric image on the
    screen of a pinhole camera (or a zone-plate one), and what comes out is
    the picture the hole really makes: the clip convolved, per colour band,
    with the Fresnel pattern of the aperture. The patterns and the pyramid's
    taps are built on the CPU (Optics.h) when a control that changes them, or
    the raster, changes; every frame runs the passes of Shaders.h.

    Host indices are the ParamIds, About last.
*/
class PinholePlugin : public CFFGLPlugin
{
public:
	PinholePlugin();

	FFResult InitGL( const FFGLViewportStruct* viewport ) override;
	FFResult ProcessOpenGL( ProcessOpenGLStruct* input ) override;
	FFResult DeInitGL() override;

	FFResult SetFloatParameter( unsigned int index, float value ) override;
	float GetFloatParameter( unsigned int index ) override;
	char* GetTextParameter( unsigned int index ) override;
	/// The base class's stub fails, and a failed default deletes the instance
	/// -- so without this no real host can load the plugin.
	FFResult SetTextParameter( unsigned int index, const char* value ) override;

	void SetById( unsigned int id, float value )
	{
		SetFloatParameter( id, value );
	}
	float GetById( unsigned int id ) const
	{
		return id < PT_COUNT ? params[ id ] : 0.0f;
	}

	/// The controls in physical units.
	Settings CurrentSettings() const;

	//-------------------------------------------------------------------
	// For the harness. Nothing in the plugin's own operation calls these.
	//-------------------------------------------------------------------
	PluginHooks& HooksForTest()
	{
		return hooks;
	}
	const optics::Profile& LastProfile() const
	{
		return profile;
	}
	const optics::Kernel& LastKernel() const
	{
		return kernel;
	}
	/// ms the last rebuild of the patterns and taps took on the CPU (0 when
	/// the last frame needed none).
	double LastRebuildMs() const
	{
		return lastRebuildMs;
	}
	int Rebuilds() const
	{
		return rebuilds;
	}
	/// How many rebuilds recomputed the monochromatic patterns (a change of
	/// raster or of the governor's factor only resamples the last ones).
	int PatternBuilds() const
	{
		return patternBuilds;
	}
	/// 0: the governor runs; N > 0: the factor is pinned at N. The harness
	/// pins 1 for every measurement but the governor's own.
	void SetGovernorForTest( int pin )
	{
		governorPin = pin;
		if( pin > 0 )
			factor = pin;
		else
			startCoarse = softwareRenderer;
	}
	/// Treat the renderer as a software one (the harness, on a GPU).
	void SetSoftwareForTest( bool software )
	{
		softwareRenderer = software;
	}
	int GovernorFactor() const
	{
		return factor;
	}
	/// The aperture the settings make (the harness's geometry checks).
	optics::Aperture ApertureFor( const Settings& s ) const;

private:
	struct Key
	{
		int aperture = -1, zones = 0, height = 0, factor = 1;
		double diameter = 0, focus = 0, distance = 0;
		bool operator==( const Key& o ) const
		{
			return aperture == o.aperture && zones == o.zones && height == o.height && diameter == o.diameter && focus == o.focus
			       && distance == o.distance && factor == o.factor;
		}
		/// What the monochromatic patterns depend on: not the raster.
		bool SamePatterns( const Key& o ) const
		{
			return aperture == o.aperture && zones == o.zones && diameter == o.diameter && focus == o.focus && distance == o.distance;
		}
	};

	bool ensureBuffers( int width, int height, bool core );
	void rebuild( const Settings& s, int height, int f );
	void uploadTaps();
	void draw( PassBuffer& target );
	void render( const FFGLTextureStruct* input, const GLint* hostViewport, GLuint hostFBO, int width, int height, const Settings& s );
	void beginTiming( size_t pixels );
	void endTiming();
	void readTimings();
	void releaseGL();

	GLint where( const ffglex::FFGLShader& shader, const char* name );

	float params[ PT_COUNT ] = {};
	PluginHooks hooks;

	optics::Profile profile;
	optics::Kernel kernel;
	optics::Patterns patterns;
	Key built;
	bool haveKernel      = false;
	bool havePatterns    = false;
	double lastRebuildMs = 0.0;
	int rebuilds         = 0;
	int patternBuilds    = 0;

	//The governor.
	static constexpr int kQueries = 4;
	int factor            = 1;
	int governorPin       = 0;
	bool softwareRenderer = false;
	bool startCoarse      = false;
	bool timerQueries     = false;
	double costPerPixel   = 0.0;///< ms a coarse pixel, at `factor`
	GLuint queries[ kQueries ] {};
	size_t queryPixels[ kQueries ] {};
	int queryFactor[ kQueries ] {};
	bool queryBusy[ kQueries ] {};
	int queryNext    = 0;
	int queryRunning = -1;

	ffglex::FFGLShader linearShader, downShader, ringShader, finalShader;
	GLuint vao = 0, tapTexture = 0;
	std::vector< std::pair< std::pair< GLuint, const char* >, GLint > > uniformCache;

	PassBuffer level[ optics::kMaxLevels + 1 ];
	/// sum[ k ], k >= 1: level k's ring and everything coarser. sum[ 0 ] only
	/// at the governor's Factor > 1: the coarse raster's whole picture.
	PassBuffer sum[ optics::kMaxLevels + 1 ];
};

} // namespace pinhole
