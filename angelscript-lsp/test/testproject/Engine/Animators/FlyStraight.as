shared class AnimatorFlyStraight : Animator, ISerializable
{
    // Constructor
    AnimatorFlyStraight(const vector3df &in startPoint, const vector3df &in endPoint, uint timeForWay,
                        bool loop, uint now, bool deleteMeAfterEndReached,
                        bool animateCameraTargetInsteadOfPosition, bool deleteNodeAfterEndReached)
    {
        Start = startPoint;
        End = endPoint;
        WayLength = 0.0f;
        TimeFactor = 0.0f;
        StartTime = now;
        TimeForWay = timeForWay;
        Loop = loop;
        DeleteMeAfterEndReached = deleteMeAfterEndReached;
        AnimateCameraTargetInsteadOfPosition = animateCameraTargetInsteadOfPosition;
        DeleteSceneNodeAfterEndReached = deleteNodeAfterEndReached;
        @ActionToExecuteWhenFinished = null;
        ExecuteActionOnEndOnlyIfTimeSmallerThen = 0;

        recalculateImmediateValues();

        TestShootCollisionWithBullet = false;
        @ShootCollisionNodeToIgnore = null;
        ShootCollisionDamage = 0;
    }

    ~AnimatorFlyStraight()
    {
        //DestroyNativeAnimatorHandle();
        print("Destroying Script-side AnimatorFlyStraight after: " + toString(debugCounter) + " Frames called" );
    }

    void recalculateImmediateValues()
    {
        Vector = End - Start;
        WayLength = Vector.getLength();
        Vector.normalize();
        TimeFactor = WayLength / TimeForWay;
    }

    //! animates a scene node
    void animate(ISceneNode@ node, uint timeMS) override
    {
        debugCounter += 1;
        if (node is null)
            return;

        const uint t = timeMS - StartTime;
        bool endReached = false;

        vector3df pos = Start;

        if (!Loop && t >= TimeForWay)
        {
            pos = End;
            endReached = true;
        }
        else
            pos += Vector * (float(t) % float(TimeForWay)) * TimeFactor;

        if (AnimateCameraTargetInsteadOfPosition)
        {
            if (node.getType() == NodeType::Camera || node.getType() == NodeType::FlaceCamera)
            {
                //ICameraSceneNode@ cam = cast<ICameraSceneNode@>(node);
                //if (cam !is null)
                //    cam.setTarget(pos);
            }
        }
        else
            node.setPosition(pos);

        bool wasJustCreated = StartTime == timeMS;

        if (TestShootCollisionWithBullet && !wasJustCreated)
            endReached = doShootCollisionTest(node) || endReached;

        if (endReached)
        {
            IAttributes@ attributes = getSceneAttributes();
            if (attributes !is null)
                attributes.setAttribute("LastBulletImpactPosition", node.getPosition());

            if (ActionToExecuteWhenFinished !is null)
            {
                bool runAction = true;
                if (ExecuteActionOnEndOnlyIfTimeSmallerThen > 0 && int(t) > ExecuteActionOnEndOnlyIfTimeSmallerThen)
                    runAction = false;

                if (runAction)
                    ActionToExecuteWhenFinished.execute(node);
            }

            if (DeleteSceneNodeAfterEndReached)
                addNodeToDeletionQueue(node);

            if (DeleteMeAfterEndReached)
                node.removeAnimator(this);
        }

        // ---- Future expansion hooks ----
        // @TODO: Collision callback for bullets, triggers, etc.
        // @TODO: AI interaction
        // @TODO: Execute additional ICCAction or script-defined actions
    }

    bool doShootCollisionTest(ISceneNode@ bulletNode) const
    {
        bulletNode.updateAbsolutePosition();
        aabb3df box = bulletNode.getTransformedBoundingBox();

        bool hit = false;
        array<ISceneNode@> nodes;
        getAllSceneNodesWithAnimator(nodes, AnimType::AI, null, ShootCollisionNodeToIgnore);

        for (uint i = 0; i < nodes.length(); ++i)
        {
            // Future: game AI interaction
            // CFlaceAnimatorGameAI@ enemyAI = cast<CFlaceAnimatorGameAI@>(nodes[i].findAnimator(AnimatorType::GameAI));
            // if (enemyAI !is null && !enemyAI.isAlive())
            //     continue;

            if (box.intersectsBox(nodes[i].getTransformedBoundingBox()))
            {
                // Future: notify AI of hit
                // if (enemyAI !is null)
                //     enemyAI.OnHit(ShootCollisionDamage, nodes[i]);
                hit = true;
                break;
            }
        }
 
        return hit;
    }

    // Serialization
    void serialize(FlaceSerializer@ serializer) override
    {
        serializer.Write3DVectF(Start);
        serializer.Write3DVectF(End);
        serializer.WriteS32(TimeForWay);
        serializer.WriteBool(Loop);

        // Future: serialize runtime flags if needed
        // serializer.WriteBool(DeleteMeAfterEndReached);
        // serializer.WriteBool(AnimateCameraTargetInsteadOfPosition);
        // serializer.WriteBool(DeleteSceneNodeAfterEndReached);
    }

    void deserialize(FlaceDeserializer@ deserializer) override
    {
        Start = deserializer.Read3DVectF();
        End = deserializer.Read3DVectF();
        TimeForWay = deserializer.ReadS32();
        Loop = deserializer.ReadBool();

        recalculateImmediateValues();

        // Future: deserialize runtime flags
        // DeleteMeAfterEndReached = deserializer.ReadBool();
        // AnimateCameraTargetInsteadOfPosition = deserializer.ReadBool();
        // DeleteSceneNodeAfterEndReached = deserializer.ReadBool();
    }

    //! Clone
    AnimatorFlyStraight@ createClone()
    {
        AnimatorFlyStraight newAnimator(Start, End, TimeForWay, Loop, StartTime,
                                         DeleteMeAfterEndReached, AnimateCameraTargetInsteadOfPosition,
                                         DeleteSceneNodeAfterEndReached);
        return newAnimator;
    }

    int debugCounter = 0;

    // Runtime flags and parameters
    vector3df Start;
    vector3df End;
    vector3df Vector;
    float WayLength;
    float TimeFactor;
    uint StartTime;
    uint TimeForWay;
    bool Loop;

    bool DeleteMeAfterEndReached;
    bool AnimateCameraTargetInsteadOfPosition;
    bool DeleteSceneNodeAfterEndReached;
    ICCActionHandler@ ActionToExecuteWhenFinished;  
    int ExecuteActionOnEndOnlyIfTimeSmallerThen;

    bool TestShootCollisionWithBullet;
    ISceneNode@ ShootCollisionNodeToIgnore;
    int ShootCollisionDamage;

    //ISceneManager@ SceneManager;

    // ---- Future expansion members ----
    // @TODO: AI callbacks
    // @TODO: Custom ICCActions
    // @TODO: Additional collision filters
}
