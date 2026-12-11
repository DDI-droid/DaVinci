// The GPU scene's draw with band quads and cells wholly outside or inside the shape skipping the curves, for the R3
// bench. Not yet exact: a tilted see-through V stroke at zoom 3 paints an edge pixel as inside (render-handover-3).
#define DV_SCENE_COVER 2
#include "scene.slang"
