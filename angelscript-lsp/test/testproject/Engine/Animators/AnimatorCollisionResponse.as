using namespace Engine::Physics;

shared class AnimatorCollisionResponse : Animator, ISerializable, IScriptAttributeSerializable, IScriptCloneable
{
    AnimatorCollisionResponse() {}

    AnimatorCollisionResponse(ISceneNode@ node)
    {
        setNode(node);
    }

    ~AnimatorCollisionResponse()
    {
        OnBeforeDeletingFromScene();
    }

    void setNode(ISceneNode@ node)
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy !is null && !proxy.isSameAnimatedNode(node))
            releaseBody();
    }

    private bool initialize(ISceneNode@ node)
    {
        if (node is null)
            return false;
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null)
            return false;
        if (!proxy.isSameAnimatedNode(node))
            releaseBody();
        IrrAPI::SceneSystem::SceneManager@ manager = node.getSceneManager();
        PhysicsSimulation@ currentSimulation = manager is null ? null : manager.getPhysicsSimulation();
        if (body !is null && currentSimulation is simulation)
            return true;
        if (body !is null)
            releaseBody();
        @simulation = currentSimulation;
        if (simulation is null)
        {
            if (!ReportedFailure) print("AnimatorCollisionResponse: physics simulation is unavailable");
            ReportedFailure = true;
            return false;
        }
        if (Radius.X <= 0.0f || Radius.Y <= 0.0f)
        {
            if (!ReportedFailure) print("AnimatorCollisionResponse: invalid character radius");
            ReportedFailure = true;
            return false;
        }
        node.updateAbsolutePosition();
        Position = node.getAbsolutePosition() - Translation;
        @body = simulation.addDynamicBody(ShapeType::CharacterAvatar, Position, vector3df(0),
                                          vector3df(Radius.X * 2.0f, Radius.Y * 2.0f, Radius.Z * 2.0f),
                                          1.0f, false);
        if (body is null || !body.enableCharacterMover())
        {
            if (!ReportedFailure) print("AnimatorCollisionResponse: could not create character mover");
            releaseBody();
            ReportedFailure = true;
            return false;
        }
        @Trace = simulation.traceBuilder();
        if (Trace is null)
        {
            if (!ReportedFailure) print("AnimatorCollisionResponse: could not create physics trace");
            releaseBody();
            ReportedFailure = true;
            return false;
        }
        float capsuleRadius = min(Radius.X, Radius.Y);
        float halfSegment = Radius.Y - capsuleRadius;
        Trace.Capsule(vector3df(0, -halfSegment, 0), vector3df(0, halfSegment, 0),
                      capsuleRadius).Radius(-min(0.02f, capsuleRadius * 0.1f)).IgnoreBody(body);
        @GroundTrace = simulation.traceBuilder();
        if (GroundTrace is null)
        {
            if (!ReportedFailure) print("AnimatorCollisionResponse: could not create ground trace");
            releaseBody();
            ReportedFailure = true;
            return false;
        }
        GroundTrace.Ray(vector3df(0), vector3df(0)).IgnoreBody(body);
        UsingCharacterMover = true;
        LastPosition = node.getPosition();
        FirstFrame = true;
        Falling = true;
        ReportedFailure = false;
        return true;
    }

    private vector3df localToWorld(ISceneNode@ node, vector3df position) const
    {
        ISceneNode@ parent = node.getParent();
        if (parent !is null)
        {
            parent.updateAbsolutePosition();
            matrix4 transform = parent.getAbsoluteTransformation();
            position = transformPoint(transform, position);
        }
        return position;
    }

    private bool setWorldPosition(ISceneNode@ node, vector3df position)
    {
        ISceneNode@ parent = node.getParent();
        if (parent !is null)
        {
            parent.updateAbsolutePosition();
            matrix4 inverse = parent.getAbsoluteTransformation();
            if (!inverse.makeInverse())
            {
                print("AnimatorCollisionResponse: parent transform is not invertible");
                return false;
            }
            position = transformPoint(inverse, position);
        }
        node.setPosition(position);
        LastPosition = position;
        node.updateAbsolutePosition();
        return true;
    }

    private vector3df transformPoint(const matrix4 &in transform, const vector3df &in point) const
    {
        return vector3df(point.X * transform.getElement(0, 0) + point.Y * transform.getElement(1, 0) + point.Z * transform.getElement(2, 0),
                         point.X * transform.getElement(0, 1) + point.Y * transform.getElement(1, 1) + point.Z * transform.getElement(2, 1),
                         point.X * transform.getElement(0, 2) + point.Y * transform.getElement(1, 2) + point.Z * transform.getElement(2, 2)) + transform.getTranslation();
    }

    private bool applyMove(ISceneNode@ node, const vector3df &in delta, bool useStep)
    {
        MoveHelper mover(Position, delta, Trace);
        mover.MaxStandableAngle = 45.0f;
        if (useStep)
            mover.TryMoveWithStep(1.0f, min(Radius.Y * 0.25f, 4.0f));
        else
            mover.TryMove(1.0f);
        if (!setWorldPosition(node, mover.Position + Translation))
            return false;
        Position = mover.Position;
        body.setPosition(Position);
        return true;
    }

    // Destination is in the same parent-relative coordinates as node.getPosition().
    bool moveTo(ISceneNode@ node, const vector3df &in destination)
    {
        if (!initialize(node) || !recoverPosition(node))
            return false;
        vector3df target = localToWorld(node, destination) - Translation;
        vector3df delta = target - Position;
        float distance = delta.getLength();
        float stepSize = min(Radius.Y * 0.25f, 4.0f);
        int steps = !Falling ? int(ceil(distance / max(stepSize * 0.5f, 0.05f))) : 1;
        if (steps < 1) steps = 1;
        if (steps > 256)
        {
            print("AnimatorCollisionResponse: requested movement exceeds step limit");
            return false;
        }
        vector3df step = delta * (1.0f / float(steps));
        for (int i = 0; i < steps; ++i)
        {
            bool wasGrounded = !Falling;
            if (!applyMove(node, step, wasGrounded))
                return false;
            if (wasGrounded && !updateGround(node, stepSize))
                return false;
        }
        return true;
    }

    // Queue controller input as a velocity so air control and gravity share one timestep.
    bool moveTo(ISceneNode@ node, const vector3df &in destination, float elapsedMs)
    {
        if (!initialize(node))
            return false;
        if (elapsedMs <= 0.0f)
        {
            setPhysicsLinearVelocity(vector3df(0));
            return true;
        }
        vector3df start = localToWorld(node, node.getPosition());
        vector3df target = localToWorld(node, destination);
        setPhysicsLinearVelocity((target - start) * (1000.0f / elapsedMs));
        return true;
    }

    private bool updateGround(ISceneNode@ node, float distance)
    {
        vector3df end = Position - vector3df(0, distance, 0);
        TraceResult ground = Trace.FromTo(Position, end).Run();
        Grounded = ground.Hit && ground.HitNormal.Y >= 0.70710678f;
        if (!Grounded)
        {
            vector3df feet = Position - vector3df(0, Radius.Y, 0);
            TraceResult support = GroundTrace.FromTo(feet + vector3df(0, 0.1f, 0),
                                                     feet - vector3df(0, distance + 0.1f, 0)).Run();
            Grounded = support.Hit && support.HitNormal.Y >= 0.70710678f;
        }
        Falling = !Grounded;
        if (Grounded)
        {
            if (ground.Hit && ground.HitNormal.Y >= 0.70710678f)
            {
                vector3df groundedPosition = Position + (end - Position) * ground.Fraction + vector3df(0, 0.05f, 0);
                if (groundedPosition != Position)
                {
                    if (!setWorldPosition(node, groundedPosition + Translation))
                        return false;
                    Position = groundedPosition;
                    body.setPosition(Position);
                }
            }
            if (MoverVelocity.Y < 0.0f) MoverVelocity.Y = 0.0f;
            Jumping = false;
        }
        return true;
    }

    private bool recoverPosition(ISceneNode@ node)
    {
        MoveHelper recovery(Position, MoverVelocity, Trace);
        recovery.SafePosition = SafePosition;
        recovery.HasSafePosition = HasSafePosition;
        if (!recovery.TryUnstuck(max(Radius.X, Radius.Y) * 2.0f))
        {
            if (!ReportedStuck) print("AnimatorCollisionResponse: unable to recover from solid geometry");
            ReportedStuck = true;
            return false;
        }
        ReportedStuck = false;
        if (recovery.Position != Position)
        {
            if (!setWorldPosition(node, recovery.Position + Translation))
                return false;
            Position = recovery.Position;
            body.setPosition(Position);
        }
        SafePosition = recovery.SafePosition;
        HasSafePosition = recovery.HasSafePosition;
        return true;
    }

    void animate(ISceneNode@ node, uint timeMs)
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null || proxy.isInEditor() || !initialize(node))
            return;
        if (FirstFrame)
        {
            LastTime = timeMs;
            FirstFrame = false;
        }
        uint elapsed = timeMs - LastTime;
        LastTime = timeMs;
        bool positionRequested = node.getPosition() != LastPosition;
        vector3df requested = node.getPosition();
        if (!recoverPosition(node))
            return;
        if (positionRequested)
        {
            if (!moveTo(node, requested))
                return;
        }

        float dt = float(elapsed) * 0.001f;
        if (MoverVelocity.Y <= 0.0f && (!Falling || MoverVelocity.Y == 0.0f) &&
            !updateGround(node, Falling ? 0.1f : min(Radius.Y * 0.25f, 4.0f)))
            return;
        if (JumpForce > 0.0f)
        {
            if (!Falling)
            {
                MoverVelocity.Y = JumpForce * 6.0f;
                Falling = true;
                Grounded = false;
                Jumping = true;
            }
            JumpForce = 0.0f;
        }
        if (dt > 0.0f)
        {
            float stepSize = min(Radius.Y * 0.25f, 4.0f);
            int steps = int(ceil(dt / 0.016f));
            if (!Falling)
            {
                float speed = max(MoverVelocity.getLength(), RequestedVelocity.getLength());
                steps = max(steps, int(ceil(speed * dt / max(stepSize * 0.75f, 0.05f))));
            }
            if (steps < 1) steps = 1;
            if (steps > 4096)
            {
                print("AnimatorCollisionResponse: requested movement exceeds step limit");
                return;
            }
            float stepDt = dt / float(steps);
            for (int i = 0; i < steps; ++i)
            {
                bool wasGrounded = !Falling;
                if (wasGrounded && HasRequestedVelocity)
                {
                    MoverVelocity.X = RequestedVelocity.X;
                    MoverVelocity.Z = RequestedVelocity.Z;
                }
                else if (!wasGrounded && HasRequestedVelocity)
                {
                    const float airControl = 30.0f;
                    const float airAcceleration = 50.0f;
                    vector3df wish(RequestedVelocity.X, 0, RequestedVelocity.Z);
                    float wishSpeed = min(wish.getLength(), airControl);
                    if (wishSpeed == 0.0f && !AffectedByGravity)
                    {
                        MoverVelocity.X = 0.0f;
                        MoverVelocity.Z = 0.0f;
                    }
                    if (wishSpeed > 0.0f)
                    {
                        wish.normalize();
                        float addSpeed = wishSpeed - MoverVelocity.dotProduct(wish);
                        if (addSpeed > 0.0f)
                            MoverVelocity += wish * min(addSpeed, airAcceleration * stepDt * wishSpeed);
                    }
                }
                if (!wasGrounded && AffectedByGravity)
                    MoverVelocity += simulation.getGravity() * stepDt;
                if (MoverVelocity.getLengthSQ() <= 0.0000000001f)
                    continue;
                MoveHelper mover(Position, MoverVelocity, Trace);
                mover.MaxStandableAngle = 45.0f;
                if (wasGrounded)
                    mover.TryMoveWithStep(stepDt, stepSize);
                else
                    mover.TryMove(stepDt);
                if (!setWorldPosition(node, mover.Position + Translation))
                    return;
                Position = mover.Position;
                MoverVelocity = mover.Velocity;
                body.setPosition(Position);
                if (wasGrounded)
                {
                    MoverVelocity.Y = 0.0f;
                    if (!updateGround(node, stepSize))
                        return;
                }
                else if (mover.HitFloor)
                {
                    MoverVelocity.Y = min(MoverVelocity.Y, 0.0f);
                    if (!updateGround(node, 0.1f))
                        return;
                }
            }
        }
    }

    bool isFalling() const { return Falling; }
    bool isUsingPhysics() const { return body !is null; }
    void jump(float speed) { if (speed > 0.0f) JumpForce = speed; }
    void setEllipsoidRadius(const vector3df &in radius) { releaseBody(); Radius = radius; }
    vector3df getEllipsoidRadius() const { return Radius; }
    void setEllipsoidTranslation(const vector3df &in translation) { releaseBody(); Translation = translation; }
    vector3df getEllipsoidTranslation() const { return Translation; }
    void setAffectedByGravity(bool enabled) { AffectedByGravity = enabled; }
    bool getAffectedByGravity() const { return AffectedByGravity; }
    void setSlidingSpeed(float speed) { SlidingSpeed = speed; }
    float getSlidingSpeed() const { return SlidingSpeed; }
    void setUseFixedSlidingSpeed() { UseFixedSlidingSpeed = true; }

    void setPhysicsLinearVelocity(const vector3df &in velocity)
    {
        RequestedVelocity = velocity;
        HasRequestedVelocity = true;
    }

    void setPhyiscLinearVelocity(const vector3df &in velocity)
    {
        setPhysicsLinearVelocity(velocity);
    }

    void clearPhysicsLinearVelocity()
    {
        RequestedVelocity = vector3df(0);
        HasRequestedVelocity = false;
        if (!Falling)
        {
            MoverVelocity.X = 0.0f;
            MoverVelocity.Z = 0.0f;
        }
    }

    private void releaseBody()
    {
        @Trace = null;
        @GroundTrace = null;
        if (body !is null && simulation !is null)
            simulation.removeBody(body);
        @body = null;
        @simulation = null;
        MoverVelocity = vector3df(0);
        RequestedVelocity = vector3df(0);
        HasRequestedVelocity = false;
        JumpForce = 0.0f;
        Falling = true;
        Grounded = false;
        Jumping = false;
        UsingCharacterMover = false;
        FirstFrame = true;
        ReportedStuck = false;
        HasSafePosition = false;
    }

    void reset() { releaseBody(); }
    void OnBeforeDeletingFromScene() { releaseBody(); }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.Write3DVectF(Radius);
        serializer.WriteF32(0.0f);
        serializer.WriteF32(AffectedByGravity ? 1.0f : 0.0f);
        serializer.WriteF32(0.0f);
        serializer.Write3DVectF(Translation);
        serializer.WriteS32(UseInclination ? 1 : 0);
        serializer.WriteS32(0);
        serializer.WriteS32(0);
        serializer.WriteF32(SlidingSpeed);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        releaseBody();
        Radius = deserializer.Read3DVectF();
        deserializer.ReadF32();
        AffectedByGravity = !iszero(deserializer.ReadF32(), 0.000001f);
        deserializer.ReadF32();
        Translation = deserializer.Read3DVectF();
        const int flags = deserializer.ReadS32();
        deserializer.ReadS32();
        deserializer.ReadS32();
        UseInclination = (flags & 1) != 0;
        SlidingSpeed = deserializer.ReadF32();
    }

    void serializeAttributes(IAttributes@ attributes)
    {
        attributes.addVector3d("Size", Radius);
        attributes.addVector3d("RelativePosition", Translation);
        attributes.addBool("AffectedByGravity", AffectedByGravity);
        attributes.addBool("EnableInclination", UseInclination);
    }

    void deserializeAttributes(IAttributes@ attributes)
    {
        releaseBody();
        attributes.getAttributeAsVector3d("Size", Radius);
        attributes.getAttributeAsVector3d("RelativePosition", Translation);
        AffectedByGravity = attributes.getAttributeAsBool("AffectedByGravity");
        UseInclination = attributes.getAttributeAsBool("EnableInclination");
    }

    INativeBridge@ createClone()
    {
        AnimatorCollisionResponse@ clone = AnimatorCollisionResponse();
        clone.Radius = Radius;
        clone.Translation = Translation;
        clone.AffectedByGravity = AffectedByGravity;
        clone.UseInclination = UseInclination;
        clone.SlidingSpeed = SlidingSpeed;
        clone.UseFixedSlidingSpeed = UseFixedSlidingSpeed;
        return clone;
    }

    private PhysicsSimulation@ simulation;
    private TraceBuilder@ Trace;
    private TraceBuilder@ GroundTrace;
    private DynamicBody@ body;
    private vector3df Radius = vector3df(6, 12, 6);
    private vector3df Translation = vector3df(0, 3, 0);
    private bool AffectedByGravity = true;
    private bool UseInclination = false;
    private float SlidingSpeed = 0.0005f;
    private bool UseFixedSlidingSpeed = false;
    private uint LastTime = 0;
    private bool FirstFrame = true;
    private bool Falling = true;
    private bool Grounded = false;
    private bool Jumping = false;
    private bool UsingCharacterMover = false;
    private bool ReportedFailure = false;
    private bool ReportedStuck = false;
    private vector3df Position;
    private vector3df LastPosition;
    private vector3df SafePosition;
    private bool HasSafePosition = false;
    private vector3df MoverVelocity;
    private vector3df RequestedVelocity;
    private bool HasRequestedVelocity = false;
    private float JumpForce = 0.0f;
}
