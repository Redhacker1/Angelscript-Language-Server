using namespace Engine::Physics;

shared class MoveHelper
{
    vector3df Position;
    vector3df Velocity;
    bool HitWall;
    bool HitFloor;
    vector3df WallNormal;
    bool StepFailed = false;
    bool SkipStep = false;
    vector3df SkipStepPosition;
    float GroundBounce;
    float WallBounce;
    float MaxStandableAngle;

    TraceBuilder@ Trace;
    private uint64 m_SolidCollisionFlags;

    MoveHelper(vector3df position, vector3df velocity, uint64 SolidCollisionFlags = 0xFFFFFFFFFFFFFFFF)
    {
        Position = position;
        Velocity = velocity;

        GroundBounce = 0.0f;
		WallBounce = 0.0f;
		MaxStandableAngle = 10.0f;

        m_SolidCollisionFlags = SolidCollisionFlags;
        @Trace = TraceBuilder::Trace().SetCollisionMask(uint64(-1), SolidCollisionFlags);
    }

    MoveHelper(vector3df position, vector3df velocity, TraceBuilder@ trace)
    {
        Position = position;
        Velocity = velocity;
        GroundBounce = 0.0f;
        WallBounce = 0.0f;
        MaxStandableAngle = 10.0f;
        @Trace = trace;
    }

    MoveHelper@ Copy()
    {
        MoveHelper@ copy = MoveHelper(Position, Velocity, Trace);
        copy.GroundBounce = GroundBounce;
        copy.WallBounce = WallBounce;
        copy.MaxStandableAngle = MaxStandableAngle;
        copy.SafePosition = SafePosition;
        copy.HasSafePosition = HasSafePosition;
        return copy;
    }
    
    TraceResult TraceFromTo( vector3df start, vector3df end )
	{
        TraceResult result = Trace.FromTo( start, end ).Run();
        result.EndPosition = start + (end - start) * result.Fraction;
        return result;
	}

    TraceResult TraceDirection( vector3df down )
	{
		return TraceFromTo( Position, Position + down );
	}

    /// <summary>
	/// Try to move to the position. Will return the fraction of the desired velocity that we traveled.
	/// Position and Velocity will be what we recommend using.
	/// </summary>
	float TryMove( float timestep )
	{
		float timeLeft = timestep;
		float travelFraction = 0;
		HitWall = false;
        HitFloor = false;
        WallNormal = vector3df(0);

        const int maxPlanes = 5;
        VelocityClipPlanes@ moveplanes;

		for ( int bump = 0; bump < maxPlanes; bump++ )
		{
			if ( Velocity.getLengthSQ() <= 0.0000000001f )
				break;

			TraceResult pm = TraceFromTo( Position, Position + Velocity * timeLeft );

			travelFraction += pm.Fraction;

			if ( pm.Hit )
			{
                if (moveplanes is null)
                    @moveplanes = VelocityClipPlanes(Velocity, maxPlanes);
				// There's a bug with sweeping where sometimes the end position is starting in solid, so we get stuck.
				// Push back by a small margin so this should never happen.
                if (pm.HitNormal.getLengthSQ() < 0.000001f)
                {
                    if (pm.StartedSolid && TryUnstuck(0.25f))
                        continue;
                    print("MoveHelper: cannot resolve collision in solid geometry");
                    Velocity = vector3df(0);
                    break;
                }
				Position = pm.EndPosition + pm.HitNormal * 0.03125f;
			}
			else
			{
				Position = pm.EndPosition;

				break;
			}

            if (pm.Fraction > 0.00001f)
			    moveplanes.StartBump( Velocity );

            bool isFloor = IsFloor(pm);
            if (isFloor && Velocity.Y <= 0.0f)
                HitFloor = true;
            if (!isFloor)
                WallNormal = pm.HitNormal;
			if ( bump == 0 && !isFloor )
			{
				HitWall = true;
			}

			timeLeft -= timeLeft * pm.Fraction;

			if ( !moveplanes.TryAdd( pm.HitNormal, Velocity, isFloor ? GroundBounce : WallBounce ) )
				break;
		}

		if ( travelFraction == 0 )
			Velocity = vector3df(0);

		return travelFraction;
	}

    float CalulateAngle(vector3df normal, vector3df reference)
    {
        normal.normalize();
        reference.normalize();
        return acos(clamp(normal.dotProduct(reference), -1.0f, 1.0f)) * 57.2957795f;
    }

    /// <summary>
	/// Return true if this is the trace is a floor. Checks hit and normal angle.
	/// </summary>
	bool IsFloor( TraceResult tr )
	{
		if ( !tr.Hit ) return false;

        return CalulateAngle(tr.HitNormal, vector3df(0, 1, 0)) < MaxStandableAngle;
		//return tr.HitNormal.Angle( Vector3.Up ) < MaxStandableAngle;
	} 

    	/// <summary>
	/// Apply an amount of friction to the velocity
	/// </summary>
	void ApplyFriction( float frictionAmount, float delta )
	{
		float StopSpeed = 100.0f;

		float speed = Velocity.getLength();
		if ( speed < 0.1f ) return;

		// Bleed off some speed, but if we have less than the bleed
		//  threshold, bleed the threshold amount.
		float control = (speed < StopSpeed) ? StopSpeed : speed;

		// Add the amount to the drop amount.
		float drop = control * delta * frictionAmount;

		// scale the velocity
		float newspeed = speed - drop;
		if ( newspeed < 0 ) newspeed = 0;
		if ( newspeed == speed ) return;

		newspeed /= speed;
		Velocity *= newspeed;
	}

    /// <summary>
	/// Move our position by this delta using trace. If we hit something we'll stop,
	/// we won't slide across it nicely like TryMove does.
	/// </summary>
	TraceResult TraceMove( vector3df delta )
	{
		TraceResult tr = TraceFromTo( Position, Position + delta );
		Position = tr.EndPosition;
		return tr;
	}

    /// <summary>
	/// Like TryMove but will also try to step up if it hits a wall
	/// </summary>
	float TryMoveWithStep( float timeDelta, float stepsize )
	{
		vector3df startPosition = Position;

        vector3df startVelocity = Velocity;
        StepFailed = false;

		// Do a regular move
		float fraction = TryMove( timeDelta );
        if (!HitWall)
            return fraction;

        // Sliding along a wall for almost the whole move leaves nothing to gain from stepping.
        float intended = sqrt(startVelocity.X * startVelocity.X + startVelocity.Z * startVelocity.Z) * timeDelta;
        float moved = sqrt((Position.X - startPosition.X) * (Position.X - startPosition.X) +
                           (Position.Z - startPosition.Z) * (Position.Z - startPosition.Z));
        if (moved >= intended * 0.95f)
            return fraction;

        // The caller remembers a failed step from this exact spot so pushing against a wall stays cheap.
        if (SkipStep && startPosition.getDistanceFromSQ(SkipStepPosition) < 0.0004f)
        {
            StepFailed = true;
            return fraction;
        }
        StepFailed = true;
        MoveHelper@ stepMove = Copy();
        stepMove.Position = startPosition;
        stepMove.Velocity = startVelocity;

		// If it got all the way then that's cool, use it
		//if ( fraction.AlmostEqual( 0 ) )
		//	return fraction;

		// Move up (as much as we can)
		stepMove.TraceMove( vector3df(0, 1, 0) * stepsize );

		// Move across (using existing velocity)
		float stepFraction = stepMove.TryMove( timeDelta );

		// Move back down
		TraceResult tr = stepMove.TraceMove( vector3df(0, -1, 0) * stepsize );

		// if we didn't land on something, return
		if ( !tr.Hit ) return fraction;

		// If we landed on a wall then this is no good
		if ( CalulateAngle(tr.HitNormal, vector3df(0, 1, 0)) > MaxStandableAngle )
			return fraction;

        stepMove.Position += tr.HitNormal * 0.03125f;

		// if the original non stepped attempt moved further use that
        float distance1 = abs(startPosition.getDistanceFromSQ(vector3df(Position.X, startPosition.Y, Position.Z)));
        float stepDistance = abs(startPosition.getDistanceFromSQ(vector3df(stepMove.Position.X, startPosition.Y, stepMove.Position.Z)));
		if ( distance1 > stepDistance )
			return fraction;

		// step move moved further, copy its data to us
        StepFailed = false;
		Position = stepMove.Position;
		Velocity = stepMove.Velocity;
		HitWall = stepMove.HitWall;

		return stepFraction;
	}

    /// <summary>
	/// Test whether we're stuck, and if we are then unstuck us
	/// </summary>
	/// <returns></returns>
	bool TryUnstuck(float maxDistance = 4.0f)
	{
		TraceResult tr = TraceFromTo( Position, Position );
		if ( !tr.StartedSolid )
		{
			SafePosition = Position;
			HasSafePosition = true;
			return true;
		}

		return Unstuck(tr.Body, maxDistance);
	}

    /// <summary>
	/// We're inside something solid, lets try to get out of it.
	/// </summary>
    bool Unstuck()
    {
        return TryUnstuck();
    }

	bool Unstuck(PhysicsRigidBody@ overlapBody, float maxDistance)
	{
        const array<vector3df> directions = {
            vector3df(0, 1, 0), vector3df(1, 0, 0), vector3df(-1, 0, 0),
            vector3df(0, 0, 1), vector3df(0, 0, -1), vector3df(0, -1, 0),
            vector3df(1, 1, 0), vector3df(-1, 1, 0), vector3df(0, 1, 1), vector3df(0, 1, -1),
            vector3df(1, 0, 1), vector3df(1, 0, -1), vector3df(-1, 0, 1), vector3df(-1, 0, -1),
            vector3df(1, -1, 0), vector3df(-1, -1, 0), vector3df(0, -1, 1), vector3df(0, -1, -1)
        };
        if (maxDistance <= 0.0f)
            return false;
        // The world may have changed since the safe position was recorded.
        const bool useSafe = HasSafePosition && !TraceFromTo(SafePosition, SafePosition).StartedSolid;
        for (float distance = min(0.125f, maxDistance); ; distance = min(distance * 2.0f, maxDistance))
        {
            bool found = false;
            vector3df best;
            float bestScore = 0.0f;
            for (uint i = 0; i < directions.length(); ++i)
            {
                vector3df direction = directions[i];
                direction.normalize();
                vector3df candidate = Position + direction * distance;
                TraceResult tr = TraceFromTo(candidate, Position);
                if (tr.StartedSolid ||
                    (tr.Hit && overlapBody !is null && tr.Body !is overlapBody))
                    continue;
                // A shallow overlap can be missed by the reverse sweep at its endpoint.
                vector3df recovered = tr.Hit ? tr.EndPosition + direction * 0.03125f : candidate;
                if (TraceFromTo(recovered, recovered).StartedSolid)
                    continue;
                // Never accept a spot we could only reach by passing through geometry (e.g. the far side of a wall).
                if (useSafe && !PathClear(SafePosition, recovered))
                    continue;
                float score = useSafe ? recovered.getDistanceFromSQ(SafePosition) : float(i);
                if (!found || score < bestScore)
                {
                    found = true;
                    best = recovered;
                    bestScore = score;
                }
            }
            if (found)
            {
                Position = best;
                SafePosition = Position;
                HasSafePosition = true;
                return true;
            }
            if (distance >= maxDistance)
                break;
        }
        // Nothing nearby is reachable, so return to the last position known to be clear.
        if (useSafe)
        {
            Position = SafePosition;
            return true;
        }
        return false;
	}

    bool PathClear(vector3df from, vector3df to)
    {
        TraceResult tr = TraceFromTo(from, to);
        return !tr.StartedSolid && tr.Fraction > 0.999f;
    }

    /// Last position known to be free of overlap; used to validate recoveries.
    vector3df SafePosition;
    bool HasSafePosition = false;

}
