#include "sys/platform.h"
#include "idlib/math/Quat.h"

#include "gamesys/SysCvar.h"
#include "Entity.h"
#include "Game_local.h"

#include "JiggleBones.h"

idCVar g_jiggleBones( "g_jiggleBones", "1", CVAR_GAME | CVAR_BOOL | CVAR_ARCHIVE, "enable jiggle bone simulation" );
idCVar g_jiggleDebug( "g_jiggleDebug", "0", CVAR_GAME | CVAR_BOOL, "draw jiggle chains: red = simulated, green = animated" );

static const float	JIGGLE_STEP			= 1.0f / 120.0f;	// longest substep
static const int	JIGGLE_MAX_STEPS	= 8;				// per tick, avoids a spiral of death
static const float	JIGGLE_MAX_DT		= 0.25f;			// longer gaps reset the simulation

/*
===============================================================================

	helpers

===============================================================================
*/

// fade in / fade out time of the whole effect
static const float JIGGLE_FADE_TIME = 0.2f;

// max distance a particle may travel in one substep, as a fraction of its segment length
static const float JIGGLE_MAX_STEP_FRAC = 0.5f;

// normalises v, returns false (leaving v alone) if it is too short
static bool JiggleDir( idVec3 &v ) {
	float l = v.Length();
	if ( l < 0.0001f ) {
		return false;
	}
	v /= l;
	return true;
}

// any unit vector perpendicular to the unit vector v
static idVec3 JigglePerp( const idVec3 &v ) {
	idVec3 p = ( idMath::Fabs( v.x ) < 0.9f ) ? idVec3( 1.0f, 0.0f, 0.0f ) : idVec3( 0.0f, 1.0f, 0.0f );
	p -= v * ( p * v );
	p.Normalize();
	return p;
}

// shortest-arc rotation taking unit vector a to unit vector b, in idMat3's
// row-vector convention: b == a * JiggleArc( a, b )
static idMat3 JiggleArc( const idVec3 &a, const idVec3 &b ) {
	idVec3 k = a.Cross( b );
	float s = k.Length();
	float c = a * b;

	if ( s < 0.000001f ) {
		if ( c > 0.0f ) {
			return mat3_identity;
		}
		// opposite directions: half turn about any perpendicular axis
		k = JigglePerp( a );
		s = 0.0f;
		c = -1.0f;
	} else {
		k /= s;
	}

	const float t = 1.0f - c;
	// rows are the images of the x, y and z basis vectors (Rodrigues)
	return idMat3(	c + t * k.x * k.x,			t * k.x * k.y + s * k.z,	t * k.x * k.z - s * k.y,
					t * k.x * k.y - s * k.z,	c + t * k.y * k.y,			t * k.y * k.z + s * k.x,
					t * k.x * k.z + s * k.y,	t * k.y * k.z - s * k.x,	c + t * k.z * k.z );
}

static void JiggleSplit( const char *src, idStrList &out ) {
	idStr cur;

	out.Clear();
	for ( const char *p = src; ; p++ ) {
		if ( *p == ' ' || *p == '\t' || *p == '\0' ) {
			if ( cur.Length() ) {
				out.Append( cur );
				cur.Clear();
			}
			if ( *p == '\0' ) {
				break;
			}
		} else {
			cur.Append( *p );
		}
	}
}

/*
===============================================================================

	idJiggleChain

===============================================================================
*/

/*
================
idJiggleChain::idJiggleChain
================
*/
idJiggleChain::idJiggleChain() {
	numJoints = 0;
	hasTip = false;
	tipLocal.Zero();
	numPoints = 0;
	stiffness = 20.0f;
	damping = 6.0f;
	gravityScale = 0.2f;
	cosMaxAngle = 0.7071f;
	sinMaxAngle = 0.7071f;
	radius = 1.0f;
	numColliders = 0;
	primed = false;
	accum = 0.0f;
	for ( int c = 0; c < MAX_JIGGLE_COLLIDERS; c++ ) {
		prevColPos[c].Zero();
	}
	simRest0.Zero();
	lastStep = 0.0f;
	rotate = true;
	translate = false;
	isolate = false;
	maxOffset = 2.0f;
	offsetLimit.Set( 2.0f, 2.0f, 2.0f );
	translateDamping = 6.0f;
	translateStiffness = 20.0f;
	falloff = 0.0f;
	ground = false;
	groundHeight = 0.0f;
	impulseScale = 1.0f;
}

/*
================
idJiggleChain::Init
================
*/
bool idJiggleChain::Init( idAnimator *animator, const idDict &args, int index, const char *ownerName ) {
	idStrList	names;
	int			i;
	float		maxAngle;

	JiggleSplit( args.GetString( va( "jiggle%d_joints", index ), "" ), names );
	if ( !names.Num() ) {
		return false;
	}
	if ( names.Num() > MAX_JIGGLE_JOINTS ) {
		gameLocal.Warning( "jiggle%d on '%s': more than %d joints, ignoring the rest", index, ownerName, MAX_JIGGLE_JOINTS );
	}

	numJoints = 0;
	for ( i = 0; i < names.Num() && i < MAX_JIGGLE_JOINTS; i++ ) {
		jointHandle_t h = animator->GetJointHandle( names[i] );
		if ( h == INVALID_JOINT ) {
			gameLocal.Warning( "jiggle%d on '%s': joint '%s' not found", index, ownerName, names[i].c_str() );
			return false;
		}
		joints[ numJoints++ ] = h;
	}

	// every joint must be the direct child of the previous one, otherwise
	// rotating joint k would not carry joint k+1 with it
	const idDeclModelDef *def = animator->ModelDef();
	if ( def ) {
		for ( i = 1; i < numJoints; i++ ) {
			const jointInfo_t *info = def->GetJoint( joints[i] );
			if ( !info || info->parentNum != joints[i-1] ) {
				gameLocal.Warning( "jiggle%d on '%s': '%s' is not a child of '%s'", index, ownerName, names[i].c_str(), names[i-1].c_str() );
				return false;
			}
		}
	}

	args.GetBool( va( "jiggle%d_rotate", index ), "1", rotate );
	args.GetBool( va( "jiggle%d_translate", index ), "0", translate );
	args.GetBool( va( "jiggle%d_isolate", index ), "0", isolate );
	if ( !rotate && !translate ) {
		gameLocal.Warning( "jiggle%d on '%s': jiggle%d_rotate and jiggle%d_translate are both off", index, ownerName, index, index );
		return false;
	}
	if ( !rotate && numJoints > 1 ) {
		gameLocal.Warning( "jiggle%d on '%s': translate-only chains use a single joint, ignoring the rest", index, ownerName );
		numJoints = 1;
	}

	if ( isolate && numJoints > 1 ) {
		gameLocal.Warning( "jiggle%d on '%s': jiggle%d_isolate only works on single-joint chains (children of a rotated joint would tear away from it), ignoring it", index, ownerName, index );
		isolate = false;
	}

	hasTip = false;
	if ( rotate ) {
		hasTip = args.GetVector( va( "jiggle%d_tip", index ), "0 0 0", tipLocal ) && tipLocal.LengthSqr() > 0.0001f;
	}
	numPoints = numJoints + ( hasTip ? 1 : 0 );
	if ( rotate && numPoints < 2 ) {
		gameLocal.Warning( "jiggle%d on '%s': needs at least two joints, or one joint plus jiggle%d_tip", index, ownerName, index );
		return false;
	}

	args.GetFloat( va( "jiggle%d_stiffness", index ), "20", stiffness );
	if ( !args.FindKey( va( "jiggle%d_stiffness", index ) ) ) {
		args.GetFloat( va( "jiggle%d_elasticity", index ), "20", stiffness );		// old name
	}
	args.GetFloat( va( "jiggle%d_damping", index ), "6", damping );
	args.GetFloat( va( "jiggle%d_gravity", index ), "0.2", gravityScale );
	args.GetFloat( va( "jiggle%d_maxangle", index ), "45", maxAngle );
	args.GetFloat( va( "jiggle%d_radius", index ), "1", radius );
	{
		// "2" limits every axis; "x y z" limits each axis separately (model space)
		float lx = 2.0f, ly = 2.0f, lz = 2.0f;
		const int n = sscanf( args.GetString( va( "jiggle%d_maxoffset", index ), "2" ), "%f %f %f", &lx, &ly, &lz );
		if ( n == 1 ) {
			ly = lz = lx;
		} else if ( n != 3 ) {
			gameLocal.Warning( "jiggle%d on '%s': jiggle%d_maxoffset expects one value or \"x y z\"", index, ownerName, index );
			lx = ly = lz = 2.0f;
		}
		offsetLimit.Set( lx, ly, lz );
	}
	translateDamping = damping;		// default: same as the chain
	if ( args.FindKey( va( "jiggle%d_translatedamping", index ) ) ) {
		args.GetFloat( va( "jiggle%d_translatedamping", index ), "6", translateDamping );
	}
	translateStiffness = stiffness;		// default: same as the chain
	if ( args.FindKey( va( "jiggle%d_translatestiffness", index ) ) ) {
		args.GetFloat( va( "jiggle%d_translatestiffness", index ), "20", translateStiffness );
	}
	args.GetFloat( va( "jiggle%d_falloff", index ), "0", falloff );
	args.GetBool( va( "jiggle%d_ground", index ), "0", ground );
	args.GetFloat( va( "jiggle%d_groundheight", index ), "0", groundHeight );
	args.GetFloat( va( "jiggle%d_impulse", index ), "1", impulseScale );

	stiffness = idMath::ClampFloat( 0.0f, 500.0f, stiffness );
	damping = idMath::ClampFloat( 0.0f, 500.0f, damping );
	maxAngle = idMath::ClampFloat( 1.0f, 179.0f, maxAngle );
	cosMaxAngle = idMath::Cos( DEG2RAD( maxAngle ) );
	sinMaxAngle = idMath::Sin( DEG2RAD( maxAngle ) );
	for ( i = 0; i < 3; i++ ) {
		offsetLimit[i] = idMath::ClampFloat( 0.0f, 64.0f, idMath::Fabs( offsetLimit[i] ) );
	}
	maxOffset = offsetLimit.x;
	if ( offsetLimit.y > maxOffset ) {
		maxOffset = offsetLimit.y;
	}
	if ( offsetLimit.z > maxOffset ) {
		maxOffset = offsetLimit.z;
	}
	translateDamping = idMath::ClampFloat( 0.0f, 500.0f, translateDamping );
	translateStiffness = idMath::ClampFloat( 0.0f, 500.0f, translateStiffness );
	falloff = idMath::ClampFloat( 0.0f, 0.95f, falloff );
	impulseScale = idMath::ClampFloat( 0.0f, 10.0f, impulseScale );

	// colliders: "joint radius [ox oy oz]"
	numColliders = 0;
	for ( i = 1; i <= MAX_JIGGLE_COLLIDERS; i++ ) {
		const char *str = args.GetString( va( "jiggle%d_collide%d", index, i ), "" );
		if ( !str[0] ) {
			continue;
		}
		char	name[64];
		float	r = 0.0f;
		idVec3	o = vec3_zero;
		int		n = sscanf( str, "%63s %f %f %f %f", name, &r, &o.x, &o.y, &o.z );
		if ( n < 2 || r <= 0.0f ) {
			gameLocal.Warning( "jiggle%d_collide%d on '%s': expected \"joint radius [x y z]\"", index, i, ownerName );
			continue;
		}
		jointHandle_t h = animator->GetJointHandle( name );
		if ( h == INVALID_JOINT ) {
			gameLocal.Warning( "jiggle%d_collide%d on '%s': joint '%s' not found", index, i, ownerName, name );
			continue;
		}
		colliders[ numColliders ].joint = h;
		colliders[ numColliders ].radius = r;
		colliders[ numColliders ].offset = o;
		numColliders++;
	}

	primed = false;
	accum = 0.0f;
	return true;
}

/*
================
idJiggleChain::Clear
================
*/
void idJiggleChain::Clear( idAnimator *animator ) {
	const int numRotated = rotate ? numPoints - 1 : 0;
	for ( int k = 0; k < numRotated; k++ ) {
		animator->ClearJointOverlay( joints[k] );
	}
	if ( translate ) {
		animator->ClearJointOverlay( joints[0] );
	}
	primed = false;
}

/*
================
idJiggleChain::Simulate

Reads the pure animated pose (Neutralise() must have run on every chain first),
steps the simulation and leaves the particles ready for Apply().

org / axis: the transform that takes the animator's model space to world
space (what the render entity will use this frame).
================
*/
bool idJiggleChain::Simulate( idAnimator *animator, const idVec3 &org, const idMat3 &axis, float dt, bool reset ) {
	const int		now = gameLocal.time;
	const idMat3	axisT = axis.Transpose();
	idVec3			jOrg[ MAX_JIGGLE_JOINTS ];
	idMat3			jAxis[ MAX_JIGGLE_JOINTS ];
	idVec3			curRest[ MAX_JIGGLE_JOINTS + 1 ];
	bool			colValid[ MAX_JIGGLE_COLLIDERS ];
	idVec3			colPos[ MAX_JIGGLE_COLLIDERS ];
	int				i, k, c, it;

	idVec3          colNow[ MAX_JIGGLE_COLLIDERS ];     // collider position at the end of this substep
	idVec3          colOld[ MAX_JIGGLE_COLLIDERS ];     // ... and at the start of it
	bool            snapped = false;

	// 1. (Neutralise() has already zeroed our modifiers, so these reads give
	// the pure animated pose)

	// 2. animated pose in model space
	for ( k = 0; k < numJoints; k++ ) {
		if ( !animator->GetJointTransform( joints[k], now, jOrg[k], jAxis[k] ) ) {
			return false;
		}
		restModel[k] = jOrg[k];
	}
	if ( hasTip ) {
		restModel[ numJoints ] = jOrg[ numJoints - 1 ] + tipLocal * jAxis[ numJoints - 1 ];
	}

	// 3. animated pose in world space
	float totalLen = 0.0f;
	for ( k = 0; k < numPoints; k++ ) {
		rest[k] = org + restModel[k] * axis;
	}
	restLen[0] = 0.0f;
	for ( k = 1; k < numPoints; k++ ) {
		restLen[k] = ( rest[k] - rest[k-1] ).Length();
		totalLen += restLen[k];
	}

	// 4. (re)initialise on first run, explicit reset, or teleport
	const float jump = totalLen * 4.0f + 64.0f;
	if ( reset || !primed || ( rest[0] - prevRest[0] ).LengthSqr() > Square( jump ) ) {
		for ( k = 0; k < numPoints; k++ ) {
			pos[k] = prev[k] = prevRest[k] = rest[k];
		}
		accum = 0.0f;
		primed = true;
		snapped = true;
		simRest0 = rest[0];
		lastStep = 0.0f;
	}
	if ( !translate ) {
		pos[0] = rest[0];			// pinned to the animation
	}

	// colliders follow the animated body
	for ( c = 0; c < numColliders; c++ ) {
		idVec3 cOrg;
		idMat3 cAxis;
		colValid[c] = animator->GetJointTransform( colliders[c].joint, now, cOrg, cAxis );
		if ( colValid[c] ) {
			colPos[c] = org + ( cOrg + colliders[c].offset * cAxis ) * axis;
		}
	}
	if ( snapped ) {
		for ( c = 0; c < numColliders; c++ ) {
			if ( colValid[c] ) {
				prevColPos[c] = colPos[c];
			}
		}
	}

	// 5. Verlet in world space. Advance exactly dt each tick, split into equal
	// substeps no longer than JIGGLE_STEP. Carrying a leftover remainder between
	// ticks made the visible state lag by a varying fraction of a substep (a
	// 16 ms tick is 1.92 substeps of 1/120 s), which showed up as judder.
	int steps = 0;
	if ( dt > 0.0001f ) {
		steps = idMath::ClampInt( 1, JIGGLE_MAX_STEPS, (int)idMath::Ceil( dt / JIGGLE_STEP - 0.01f ) );
	}
	const float step = ( steps > 0 ) ? dt / (float)steps : 0.0f;
	const float stepRatio = step / JIGGLE_STEP;
	// Verlet velocity is a distance per step, so rescale it if the step length changed
	// since the previous tick (first substep only)
	const float stepScale = ( lastStep > 0.0f && step > 0.0f ) ? step / lastStep : 1.0f;
	accum = 0.0f;

	const float		dampK = idMath::Exp( -damping * step );
	const float		dampKRoot = idMath::Exp( -translateDamping * step );
	const float		stiffKRoot = 1.0f - idMath::Exp( -translateStiffness * step );
	const float		floorZ = org.z + groundHeight;
	float			stiffKArr[ MAX_JIGGLE_JOINTS + 1 ];		// per particle, softer towards the tip
	for ( k = 0; k < numPoints; k++ ) {
		const float frac = ( numPoints > 1 ) ? (float)k / (float)( numPoints - 1 ) : 0.0f;
		stiffKArr[k] = 1.0f - idMath::Exp( -stiffness * ( 1.0f - falloff * frac ) * step );
	}
	const idVec3	grav = gameLocal.GetGravity() * ( gravityScale * step * step );
	const int		iterations = ( numColliders || ground ) ? idMath::ClampInt( 3, 8, numPoints ) : 1;

	for ( i = 0; i < steps; i++ ) {
		// spread the entity's movement over the substeps
		const float t = (float)( i + 1 ) / (float)steps;
		for ( k = 0; k < numPoints; k++ ) {
			curRest[k] = prevRest[k] + ( rest[k] - prevRest[k] ) * t;
		}
		simRest0 = curRest[0];

		// root particle: pinned to the animation, or a free spring when translating
		if ( translate ) {
			idVec3 vel0 = ( pos[0] - prev[0] ) * ( i == 0 ? stepScale : 1.0f );
			const idVec3 restStep0 = ( rest[0] - prevRest[0] ) / (float)steps;
			const float maxV0 = maxOffset * JIGGLE_MAX_STEP_FRAC * stepRatio;
			idVec3 rel0 = vel0 - restStep0;
			const float rl0 = rel0.Length();
			if ( rl0 > maxV0 && rl0 > 0.0001f ) {
				rel0 *= maxV0 / rl0;
			}
			vel0 = rel0 + restStep0;
			prev[0] = pos[0];
			pos[0] += vel0 * dampKRoot + grav;
			pos[0] += ( curRest[0] - pos[0] ) * stiffKRoot;

			// per-axis limits, in model space (JOINTMOD_WORLD offsets are model space)
			idVec3 off0 = ( pos[0] - curRest[0] ) * axisT;
			off0.x = idMath::ClampFloat( -offsetLimit.x, offsetLimit.x, off0.x );
			off0.y = idMath::ClampFloat( -offsetLimit.y, offsetLimit.y, off0.y );
			off0.z = idMath::ClampFloat( -offsetLimit.z, offsetLimit.z, off0.z );
			pos[0] = curRest[0] + off0 * axis;
		} else {
			pos[0] = curRest[0];
		}
		// the rest of the chain springs towards its animated pose shifted by the root's offset
		const idVec3 rootOff = translate ? ( pos[0] - curRest[0] ) : vec3_zero;

		// colliders move smoothly across the substeps too, instead of
		// jumping once per tick
		const float tPrev = (float)i / (float)steps;
		for ( c = 0; c < numColliders; c++ ) {
			if ( colValid[c] ) {
				colOld[c] = prevColPos[c] + ( colPos[c] - prevColPos[c] ) * tPrev;
				colNow[c] = prevColPos[c] + ( colPos[c] - prevColPos[c] ) * t;
			}
		}

		// integrate, with a spring back to the animated pose
		for ( k = 1; k < numPoints; k++ ) {
			idVec3 vel = ( pos[k] - prev[k] ) * ( i == 0 ? stepScale : 1.0f );

			// a collider hitting the chain must not be able to launch it. The limit
			// applies to the velocity relative to the animated pose, so a fast-moving
			// entity doesn't get its chain's own momentum clipped.
			const idVec3 restStep = ( rest[k] - prevRest[k] ) / (float)steps;
			const float maxV = restLen[k] * JIGGLE_MAX_STEP_FRAC * stepRatio;
			idVec3 relV = vel - restStep;
			const float vl = relV.Length();
			if ( vl > maxV && vl > 0.0001f ) {
				relV *= maxV / vl;
			}
			vel = relV + restStep;
			prev[k] = pos[k];
			pos[k] += vel * dampK + grav;
			pos[k] += ( curRest[k] + rootOff - pos[k] ) * stiffKArr[k];
		}

		// constraints, parent to child
		for ( it = 0; it < iterations; it++ ) {
			for ( k = 1; k < numPoints; k++ ) {
				// rigid segment length
				idVec3 d = pos[k] - pos[k-1];
				float len = d.Length();
				if ( len > 0.0001f ) {
					pos[k] = pos[k-1] + d * ( restLen[k] / len );
				} else {
					pos[k] = pos[k-1] + ( curRest[k] - curRest[k-1] );
				}

				// cone limit around the animated segment direction
				idVec3 rd = curRest[k] - curRest[k-1];
				idVec3 cd = pos[k] - pos[k-1];
				if ( JiggleDir( rd ) && JiggleDir( cd ) ) {
					float cs = cd * rd;
					if ( cs < cosMaxAngle ) {
						idVec3 perp = cd - rd * cs;
						float pl = perp.Length();
						if ( pl < 0.0001f ) {
							perp = JigglePerp( rd );
						} else {
							perp /= pl;
						}
						cd = rd * cosMaxAngle + perp * sinMaxAngle;
						pos[k] = pos[k-1] + cd * restLen[k];
					}
				}

				// collision spheres last, so the length and cone constraints
				// above cannot push the particle back inside
				for ( c = 0; c < numColliders; c++ ) {
					if ( !colValid[c] ) {
						continue;
					}
					idVec3 dc = pos[k] - colNow[c];
					float dist = dc.Length();
					float minDist = colliders[c].radius + radius;
					if ( dist >= minDist ) {
						continue;
					}

					idVec3 n;
					if ( dist > 0.0001f ) {
						n = dc / dist;
					} else {
						// dead centre: push along the animated direction, else along the segment
						n = curRest[k] - colNow[c];
						if ( !JiggleDir( n ) ) {
							n = pos[k] - pos[k-1];
							if ( !JiggleDir( n ) ) {
								n = idVec3( 0.0f, 0.0f, 1.0f );
							}
						}
					}
					pos[k] = colNow[c] + n * minDist;

					// Verlet derives velocity from pos - prev, so the correction
					// above just became velocity. Work relative to the collider,
					// drop the part going into it, keep the sliding part.
					const idVec3 colVel = colNow[c] - colOld[c];
					idVec3 rel = ( pos[k] - prev[k] ) - colVel;
					const float into = rel * n;
					if ( into < 0.0f ) {
						rel -= n * into;
					}
					prev[k] = pos[k] - ( rel + colVel );
				}

				// floor plane, last so nothing above can push the particle through it
				if ( ground ) {
					const float minZ = floorZ + radius;
					if ( pos[k].z < minZ ) {
						pos[k].z = minZ;
						if ( pos[k].z - prev[k].z < 0.0f ) {
							prev[k].z = pos[k].z;		// drop the downward velocity
						}
					}
				}
			}
		}
	}

	for ( k = 0; k < numPoints; k++ ) {
		prevRest[k] = rest[k];
	}
	if ( steps > 0 ) {
		lastStep = step;
	}
	for ( c = 0; c < numColliders; c++ ) {
		if ( colValid[c] ) {
			prevColPos[c] = colPos[c];
		}
	}

	return true;
}

/*
================
idJiggleChain::Neutralise

Remove our overlays so the next pose read is the pure animated pose (the
regular modifiers of other systems stay in place and are part of that pose).
idJiggleBones calls this on every chain first, so the animator rebuilds the
skeleton once for all the reads that follow, not once per chain.
================
*/
void idJiggleChain::Neutralise( idAnimator *animator ) {
	const int numRot = rotate ? numPoints - 1 : 0;

	for ( int k = 0; k < numRot; k++ ) {
		animator->ClearJointOverlay( joints[k] );
	}
	if ( translate ) {
		animator->ClearJointOverlay( joints[0] );
	}
}

/*
================
idJiggleChain::Apply

Particles -> joint modifiers. weight 0..1 fades the whole effect: the
translation is scaled and each rotation is slerped towards identity.
================
*/
void idJiggleChain::Apply( idAnimator *animator, const idMat3 &axis, float weight ) {
	const int		numRot = rotate ? numPoints - 1 : 0;
	const idMat3	axisT = axis.Transpose();
	int				k;

	// Translation stage: move the root joint by its particle's offset from the
	// animated pose. JOINTMOD_WORLD position is a model-space offset. The offset
	// is measured against the animated root at the last simulated substep, so
	// ticks that ran no substep don't turn entity motion into a jump.
	idVec3 rootOffset = vec3_zero;
	if ( translate ) {
		rootOffset = ( ( pos[0] - simRest0 ) * axisT ) * weight;
	}
	const int overlayFlags = isolate ? JOINTOVERLAY_ISOLATE : 0;

	// translate-only chain: a single overlay on the root, no rotation
	if ( numRot == 0 ) {
		if ( translate ) {
			animator->SetJointOverlay( joints[0], overlayFlags, rootOffset, mat3_identity );
		}
		return;
	}

	// Rotation stage: joint k is rotated (in model space, after its parents'
	// rotations) so that the segment k -> k+1 points at the simulated particle.
	// Q is the product of the rotations applied to the chain so far, so a * Q is
	// where the animated segment direction ends up once the parents have moved.
	idMat3 Q = mat3_identity;
	for ( k = 0; k < numRot; k++ ) {
		idVec3 a = restModel[k+1] - restModel[k];
		idVec3 b = pos[k+1] - pos[k];
		idMat3 M = mat3_identity;

		if ( JiggleDir( a ) && JiggleDir( b ) ) {
			if ( !isolate ) {
				a = a * Q;		// isolated joints are not inherited by their children, so no accumulation
			}
			b = b * axisT;
			if ( JiggleDir( b ) ) {
				M = JiggleArc( a, b );
			}
		}

		// fade: slerp the rotation towards identity
		if ( weight < 0.999f ) {
			idQuat q;
			q.Slerp( idQuat( 0.0f, 0.0f, 0.0f, 1.0f ), M.ToQuat(), weight );
			M = q.ToMat3();
		}

		// one overlay per joint: joint 0 also carries the translation offset
		animator->SetJointOverlay( joints[k], overlayFlags, ( k == 0 ) ? rootOffset : vec3_zero, M );
		if ( !isolate ) {
			Q = Q * M;
		}
	}
}

/*
================
idJiggleChain::AddImpulse

worldVel is a world-space velocity in units per second. The tip gets the full
kick and the root a quarter of it; a translate root is kicked too.
================
*/
void idJiggleChain::AddImpulse( const idVec3 &worldVel ) {
	if ( !primed || impulseScale <= 0.0f ) {
		return;
	}
	const int first = translate ? 0 : 1;
	for ( int k = first; k < numPoints; k++ ) {
		const float w = ( numPoints > 1 ) ? 0.25f + 0.75f * (float)k / (float)( numPoints - 1 ) : 1.0f;
		prev[k] -= worldVel * ( ( lastStep > 0.0f ? lastStep : JIGGLE_STEP ) * w * impulseScale );
	}
}

/*
================
idJiggleChain::DebugDraw
================
*/
void idJiggleChain::DebugDraw() const {
	if ( !primed ) {
		return;
	}
	if ( translate ) {
		gameRenderWorld->DebugLine( colorYellow, simRest0, pos[0] );
		gameRenderWorld->DebugCircle( colorRed, pos[0], idVec3( 0.0f, 0.0f, 1.0f ), 1.0f, 8 );
	}
	for ( int k = 1; k < numPoints; k++ ) {
		gameRenderWorld->DebugLine( colorGreen, rest[k-1], rest[k] );
		gameRenderWorld->DebugLine( colorRed, pos[k-1], pos[k] );
	}
}

/*
===============================================================================

	idJiggleBones

===============================================================================
*/

/*
================
idJiggleBones::idJiggleBones
================
*/
idJiggleBones::idJiggleBones() {
	owner = NULL;
	parsed = false;
	suspended = false;
	applied = false;
	needReset = true;
	lastTime = -1;
	weight = 0.0f;
}

/*
================
idJiggleBones::~idJiggleBones
================
*/
idJiggleBones::~idJiggleBones() {
	chains.DeleteContents( true );
}

/*
================
idJiggleBones::SetOwner

Parsing is deferred to the first Update so the model and its joints are
guaranteed to be set up, whatever order the spawn functions ran in.
================
*/
void idJiggleBones::SetOwner( idEntity *ent ) {
	owner = ent;
}

/*
================
idJiggleBones::Reset
================
*/
void idJiggleBones::Reset() {
	needReset = true;
}

/*
================
idJiggleBones::AddImpulse
================
*/
void idJiggleBones::AddImpulse( const idVec3 &worldVel ) {
	for ( int i = 0; i < chains.Num(); i++ ) {
		chains[i]->AddImpulse( worldVel );
	}
}

/*
================
idJiggleBones::SetSuspended
================
*/
void idJiggleBones::SetSuspended( bool suspend ) {
	suspended = suspend;
}

/*
================
idJiggleBones::Parse
================
*/
void idJiggleBones::Parse() {
	idAnimator *animator = owner->GetAnimator();

	if ( !animator || !animator->ModelHandle() ) {
		return;		// try again next tick
	}
	parsed = true;

	for ( int i = 1; i <= MAX_JIGGLE_CHAINS; i++ ) {
		if ( !owner->spawnArgs.FindKey( va( "jiggle%d_joints", i ) ) ) {
			continue;
		}
		idJiggleChain *chain = new idJiggleChain;
		if ( chain->Init( animator, owner->spawnArgs, i, owner->name.c_str() ) ) {
			chains.Append( chain );
		} else {
			delete chain;
		}
	}
}

/*
================
idJiggleBones::ClearAll
================
*/
void idJiggleBones::ClearAll( idAnimator *animator ) {
	for ( int i = 0; i < chains.Num(); i++ ) {
		chains[i]->Clear( animator );
	}
	applied = false;
	needReset = true;
}

/*
================
idJiggleBones::Update
================
*/
bool idJiggleBones::Update() {
	if ( !owner ) {
		return false;
	}
	if ( !parsed ) {
		Parse();
	}
	if ( !chains.Num() ) {
		return false;
	}

	idAnimator *animator = owner->GetAnimator();
	if ( !animator || !animator->ModelHandle() ) {
		return false;
	}

	// Nothing to see (switched off, hidden, or outside the player's PVS): drop the
	// modifiers so the skeleton goes back to the cheap path. Nobody can see the
	// chains, so there is no fade; coming back ramps in from the animated pose.
	if ( !g_jiggleBones.GetBool() || owner->IsHidden() ||
		!gameLocal.GetLocalPlayer() || !gameLocal.InPlayerPVS( owner ) ) {
		weight = 0.0f;
		if ( applied ) {
			ClearAll( animator );
			return true;
		}
		return false;
	}

	// Suspended (ragdoll etc): fade out while still simulating, then clear.
	const float target = suspended ? 0.0f : 1.0f;
	if ( target <= 0.0f && weight <= 0.0f ) {
		if ( applied ) {
			ClearAll( animator );
			return true;
		}
		return false;
	}

	const int now = gameLocal.time;
	bool reset = needReset || lastTime < 0;
	float dt = 0.0f;

	if ( !reset ) {
		dt = MS2SEC( now - lastTime );
		if ( dt <= 0.0f ) {
			return false;		// already ran this tick
		}
		if ( dt > JIGGLE_MAX_DT ) {
			reset = true;
		}
	}
	lastTime = now;
	needReset = false;

	// ramp the blend weight towards its target (fade in / fade out)
	if ( dt > 0.0f ) {
		const float rate = dt / JIGGLE_FADE_TIME;
		weight = idMath::ClampFloat( 0.0f, 1.0f, weight + ( target > weight ? rate : -rate ) );
	}

	// same transform the render entity will get in idEntity::UpdateModelTransform
	idVec3	org, o;
	idMat3	axis, a;
	if ( owner->GetPhysicsToVisualTransform( o, a ) ) {
		axis = a * owner->GetPhysics()->GetAxis();
		org = owner->GetPhysics()->GetOrigin() + o * axis;
	} else {
		axis = owner->GetPhysics()->GetAxis();
		org = owner->GetPhysics()->GetOrigin();
	}

	bool	ok[ MAX_JIGGLE_CHAINS ];
	int		i;

	// 1. neutralise every chain first, so the animator rebuilds the skeleton
	//    once for all the pose reads below instead of once per chain
	for ( i = 0; i < chains.Num(); i++ ) {
		chains[i]->Neutralise( animator );
	}

	// 2. read the animated pose and simulate
	for ( i = 0; i < chains.Num(); i++ ) {
		ok[i] = chains[i]->Simulate( animator, org, axis, dt, reset );
	}

	// 3. write the modifiers
	bool changed = false;
	for ( i = 0; i < chains.Num(); i++ ) {
		if ( ok[i] ) {
			chains[i]->Apply( animator, axis, weight );
			changed = true;
		}
		if ( g_jiggleDebug.GetBool() ) {
			chains[i]->DebugDraw();
		}
	}
	applied = true;
	return changed;
}