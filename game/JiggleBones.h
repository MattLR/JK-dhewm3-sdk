/*
===========================================================================

JiggleBones - secondary motion (hair, tails, cloth strips, antennae) for
animated entities, built on idAnimator joint modifiers.

Include after Game_local.h.

How it works
------------
Each "chain" is a list of joints, root to tip, where every joint is the
direct child of the previous one. Joint k is rotated so that the segment
k -> k+1 points at a simulated particle. The root joint of the chain is
pinned to the animation; everything below it is simulated in WORLD space
(so the chain lags and swings when the entity moves or turns) and is pulled
back towards the animated pose by a spring.

Each tick:
  1. reset our modifiers to identity
  2. read the pure animated pose (no lag, no stripping of old modifiers)
  3. run a Verlet simulation, split into equal substeps that add up to the tick
  4. write one JOINTMOD_WORLD rotation per joint, accumulating the parents'
     rotations so children inherit them correctly

EntityDef keys (N = 1..8)
-------------------------
  "jiggleN_joints"    "ponytail1 ponytail2 ponytail3"   required, root to tip
  "jiggleN_tip"       "4 0 0"     optional virtual tip, in the LAST joint's
                                  local space. Use it when the model has no
                                  end joint, so the last joint can swing too.
  "jiggleN_stiffness"  "20"       pull back to the animated pose (1/s)
                                  (jiggleN_elasticity is still read as a fallback)
  "jiggleN_damping"    "6"        velocity loss (1/s) for the swinging chain
  "jiggleN_gravity"    "0.2"      multiplier on the world gravity vector
  "jiggleN_maxangle"   "45"       max degrees each segment may deviate from
                                  its animated direction
  "jiggleN_radius"     "1"        particle radius for collision
  "jiggleN_collideM"   "joint radius [ox oy oz]"   M = 1..8, sphere collider
                                  on a joint, optional offset in joint space
  "jiggleN_rotate"     "1"        swing the joints toward the simulated particles
  "jiggleN_translate"  "0"        also (or only) move the ROOT joint by its
                                  particle's offset from the animated pose, for
                                  soft-body bounce (bellies, cheeks, chests).
                                  A translate-only chain uses a single joint.
  "jiggleN_isolate"    "0"        single-joint chains only (translate, or rotate with a tip): affect
                                  just this joint, its children stay where the animation puts
                                  them (overlay ISOLATE flag). Ignored with a warning otherwise.
  "jiggleN_maxoffset"  "2"        furthest the root joint may move (translate): one
                                  value for all axes, or "x y z" limits in the
                                  entity's model space. 0 locks that axis.
  "jiggleN_translatedamping" "6"  velocity loss for the translating root
                                  (default: same as jiggleN_damping)
  "jiggleN_translatestiffness" "20"  spring of the translating root
                                  (default: same as jiggleN_stiffness)
  "jiggleN_falloff"    "0"        0..0.95: how much softer the tip is than the root
  "jiggleN_ground"     "0"        keep the particles above a floor plane
  "jiggleN_groundheight" "0"      plane height above the entity origin (world z)
  "jiggleN_impulse"    "1"        scale for AddImpulse() on this chain

CVars
-----
  g_jiggleBones 1     master switch
  g_jiggleDebug 1     red = simulated chain, green = animated pose

===========================================================================
*/

#ifndef __GAME_JIGGLEBONES_H__
#define __GAME_JIGGLEBONES_H__

const int MAX_JIGGLE_CHAINS		= 8;
const int MAX_JIGGLE_JOINTS		= 16;
const int MAX_JIGGLE_COLLIDERS	= 8;

typedef struct jiggleCollider_s {
	jointHandle_t	joint;
	float			radius;
	idVec3			offset;			// joint space
} jiggleCollider_t;

/*
===============================================================================

	idJiggleChain

===============================================================================
*/
class idJiggleChain {
public:
						idJiggleChain();

	bool				Init( idAnimator *animator, const idDict &args, int index, const char *ownerName );

	// Each tick idJiggleBones runs Neutralise on every chain, then Simulate on
	// every chain, then Apply, so the skeleton is rebuilt once per entity
	// instead of once per chain.
	void				Neutralise( idAnimator *animator );

	// returns false if the animated pose could not be read
	bool				Simulate( idAnimator *animator, const idVec3 &org, const idMat3 &axis, float dt, bool reset );

	// weight 0..1 blends the modifiers in; 1 is the full effect
	void				Apply( idAnimator *animator, const idMat3 &axis, float weight );
	void				Clear( idAnimator *animator );
	void				DebugDraw() const;

	// kick the particles: world-space velocity in units per second
	void				AddImpulse( const idVec3 &worldVel );

private:
	// setup
	int					numJoints;
	jointHandle_t		joints[ MAX_JIGGLE_JOINTS ];
	bool				hasTip;
	idVec3				tipLocal;
	int					numPoints;			// numJoints + ( hasTip ? 1 : 0 )

	float				stiffness;
	float				damping;
	float				gravityScale;
	float				cosMaxAngle;
	float				sinMaxAngle;
	float				radius;

	bool				rotate;				// swing joints toward the particles
	bool				translate;			// move the root joint by its particle's offset
	bool				isolate;			// single-joint chains: child joints do not follow (needs overlay patch)
	float				maxOffset;			// translate: largest per-axis limit
	idVec3				offsetLimit;		// translate: limit per axis, model space
	float				translateDamping;	// translate: velocity loss of the root
	float				translateStiffness;	// translate: spring of the root
	float				falloff;			// 0..0.95, softer springs towards the tip
	bool				ground;				// floor plane clamp
	float				groundHeight;		// ... height above the entity origin
	float				impulseScale;

	int					numColliders;
	jiggleCollider_t	colliders[ MAX_JIGGLE_COLLIDERS ];

	// state
	bool				primed;
	float				accum;				// unused, kept for layout
	float				lastStep;			// substep length used by the previous tick
	idVec3				pos[ MAX_JIGGLE_JOINTS + 1 ];			// world space particles
	idVec3				prev[ MAX_JIGGLE_JOINTS + 1 ];
	idVec3				rest[ MAX_JIGGLE_JOINTS + 1 ];			// animated pose, world space
	idVec3				prevRest[ MAX_JIGGLE_JOINTS + 1 ];		// ... last tick
	idVec3				prevColPos[ MAX_JIGGLE_COLLIDERS ];		// collider positions, last tick
	idVec3				simRest0;								// animated root, at the last simulated substep
	idVec3				restModel[ MAX_JIGGLE_JOINTS + 1 ];		// animated pose, model space
	float				restLen[ MAX_JIGGLE_JOINTS + 1 ];		// segment length to the parent point
};

/*
===============================================================================

	idJiggleBones

	One per entity. Owns the chains described by the entity's spawnArgs.

===============================================================================
*/
class idJiggleBones {
public:
						idJiggleBones();
						~idJiggleBones();

	void				SetOwner( idEntity *ent );

	// call once per game tick from idAnimatedEntity::UpdateAnimation(), before
	// the bounds are computed. Returns true if the joint modifiers changed.
	bool				Update();

	// snap to the animated pose on the next Update (teleport, respawn, ...)
	void				Reset();

	// kick every chain: world-space velocity in units per second
	void				AddImpulse( const idVec3 &worldVel );

	// suspend while something else owns the skeleton (ragdoll / AF active).
	// The chains fade out over a fraction of a second rather than popping.
	void				SetSuspended( bool suspend );

	bool				IsEmpty() const { return chains.Num() == 0; }

private:
	void				Parse();
	void				ClearAll( idAnimator *animator );

	idEntity *			owner;
	idList<idJiggleChain *>	chains;
	bool				parsed;
	bool				suspended;
	bool				applied;			// modifiers currently set on the animator
	bool				needReset;
	float				weight;				// 0..1 blend of the modifiers, ramps in and out
	int					lastTime;
};

#endif /* !__GAME_JIGGLEBONES_H__ */