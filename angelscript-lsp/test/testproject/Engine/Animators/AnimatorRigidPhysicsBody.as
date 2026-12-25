shared class AnimatorRigidPhysicsBody : Animator, ISerializable
{
    AnimatorRigidPhysicsBody()
    {
        ShapeType_ = ShapeType::Box;
        AdditionalRotation = vector3df(0,0,0);
        AdditionalPosition = vector3df(0,0,0);
        Size = vector3df(10);
        Density = 1.0f;
        DoActionOnImpact = false;
        TriggerMaximalEveryMs = 100;
        MinimalForceToTrigger = 3.2f;
        LastActionTriggered = 0;
        updateAdditionalTransform();
    }

    ~AnimatorRigidPhysicsBody()
    {
        OnBeforeDeletingFromScene();
    }

    void OnBeforeDeletingFromScene()
    {
        if (body !is null)
        {
            IAnimator@ proxy = internal_GetAnimProxy(this);
            if (proxy !is null)
            {
                IrrAPI::SceneSystem::SceneManager@ manager = proxy.getSceneManager();
                if (manager !is null)
                {
                    PhysicsSimulation@ simulation = manager.getPhysicsSimulation();
                    if (simulation !is null)
                        simulation.removeBody(body);
                }
            }
            @body = null;
        }
    }

    void animate(ISceneNode@ node, uint timeMs)
    {
        if (node is null)
            return;

        if (!IsInitialized)
            initPhysics(node);

        if (body is null)
            return;

        matrix4 mat = body.getTransformation();
        mat = mat * InvertedAdditionalTransformation;
        node.setPosition(mat.getTranslation());
        node.setRotation(mat.getRotationDegrees());

        if (DoActionOnImpact && ActionOnImpact !is null && body.getLastImpactTime() != 0)
        {
            if (LastActionTriggered == 0 || TriggerMaximalEveryMs == 0 ||
                timeMs > LastActionTriggered + uint(TriggerMaximalEveryMs))
            {
                if (MinimalForceToTrigger == 0.0f || body.getLastImpactForce() > MinimalForceToTrigger)
                {
                    LastActionTriggered = timeMs;
                    IAnimator@ proxy = internal_GetAnimProxy(this);
                    if (proxy !is null)
                        proxy.executeAction(ActionOnImpact, node);
                }
            }
            body.setLastImpactTime(0);
        }
    }

    void initPhysics(ISceneNode@ node)
    {
        IsInitialized = true;
        if (node is null)
            return;

        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null)
            return;
        IrrAPI::SceneSystem::SceneManager@ manager = proxy.getSceneManager();
        if (manager is null)
            return;
        PhysicsSimulation@ simulation = manager.getPhysicsSimulation();
        if (simulation is null)
            return;

        const vector3df bodyPosition = node.getAbsolutePosition() - AdditionalPosition;
        const vector3df bodyRotation = node.getRotation() - AdditionalRotation;
        @body = simulation.addDynamicBody(ShapeType_, bodyPosition, bodyRotation, node.getScale() * Size, Density, AffectedByGravity);
        updateAdditionalTransform();
    }

    void updateAdditionalTransform()
    {
        InvertedAdditionalTransformation.makeIdentity();
        InvertedAdditionalTransformation.setTranslation(AdditionalPosition);
        InvertedAdditionalTransformation.setRotationDegrees(AdditionalRotation);
        InvertedAdditionalTransformation.makeInverse();
    }

    void setAffectedByGravity(bool enabled)
    {
        AffectedByGravity = enabled;
    }

    bool getAffectedByGravity() const
    {
        return AffectedByGravity;
    }

    void setPhysicsLinearVelocity(const vector3df&in velocity)
    {
        if (body !is null)
            body.setLinearVelocity(velocity);
    }

    bool isUsingPhysics() const
    {
        return body !is null;
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteS32(int(ShapeType_));
        serializer.WriteF32(Density);
        serializer.Write3DVectF(AdditionalPosition);
        serializer.Write3DVectF(AdditionalRotation);
        serializer.Write3DVectF(Size);
        serializer.WriteS32(0);
        serializer.WriteBool(DoActionOnImpact);
        serializer.WriteS32(ActionOnImpact is null ? 0 : 1);
        if (ActionOnImpact !is null)
            ActionOnImpact.serialize(serializer);
        serializer.WriteS32(TriggerMaximalEveryMs);
        serializer.WriteF32(MinimalForceToTrigger);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        ShapeType_ = ShapeType(deserializer.ReadS32());
        Density = deserializer.ReadF32();
        AdditionalPosition = deserializer.Read3DVectF();
        AdditionalRotation = deserializer.Read3DVectF();
        Size = deserializer.Read3DVectF();
        deserializer.ReadS32();
        DoActionOnImpact = deserializer.ReadBool();
        @ActionOnImpact = null;
        if (deserializer.ReadS32() != 0)
        {
            ICCActionHandler@ handler = ICCActionHandler();
            handler.deserialize(deserializer);
            @ActionOnImpact = handler;
        }
        TriggerMaximalEveryMs = deserializer.ReadS32();
        MinimalForceToTrigger = deserializer.ReadF32();
        IsInitialized = false;
        LastActionTriggered = 0;
        updateAdditionalTransform();
    }

    DynamicBody@ body;
    ShapeType ShapeType_ = ShapeType::Box;
    vector3df AdditionalRotation;
    vector3df AdditionalPosition;
    vector3df Size;
    float Density = 1.0f;
    bool AffectedByGravity = true;
    bool DoActionOnImpact = false;
    ICCActionHandler@ ActionOnImpact;
    int TriggerMaximalEveryMs = 100;
    float MinimalForceToTrigger = 3.2f;
    uint LastActionTriggered = 0;
    bool IsInitialized = false;
    matrix4 InvertedAdditionalTransformation;
}
