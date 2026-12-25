shared class AnimatorThirdPersonCamera : Animator, ISerializable, IScriptCloneable, IScriptAttributeSerializable, IScriptAnimatorActions
{
    ISceneNode@ getNodeToFollow(ISceneNode@ cameraNode) const
    {
        return cameraNode is null || SceneNodeIDToFollow == -1 ? null : internal_GameAINodeById(cameraNode, SceneNodeIDToFollow);
    }

    void animate(ISceneNode@ node, uint timeMs)
    {
        if (node is null || node.getType() != NodeType::FlaceCamera)
            return;

        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null)
            return;
        if (!proxy.isSameAnimatedNode(node))
            resetFollowState();

        if (SceneNodeIDToFollow != ResolvedNodeId)
            resetFollowState();

        ISceneNode@ followed = SceneNodeIDToFollow == -1 ? null : internal_GameAINodeById(node, SceneNodeIDToFollow);
        if (followed is null)
        {
            resetFollowState();
            return;
        }
        ResolvedNodeId = SceneNodeIDToFollow;

        if (FirstUpdate)
        {
            followed.updateAbsolutePosition();
            node.updateAbsolutePosition();
            DeltaToCenterOfFollowObject = followed.getNodeBoundingBox().getExtent() * 0.5f;
            DeltaToCenterOfFollowObject.X = 0.0f;
            DeltaToCenterOfFollowObject.Z = 0.0f;
            LastAnimationTime = timeMs;
            FirstUpdate = false;
        }

        const vector3df target = followed.getAbsolutePosition() + DeltaToCenterOfFollowObject + vector3df(0.0f, TargetHeight, 0.0f);
        if (proxy.isInEditor() || !IsAnimatorCameraActive(node))
            return;

        if (iszero(InitialDeltaToObject.X, 0.000001f) && iszero(InitialDeltaToObject.Y, 0.000001f) && iszero(InitialDeltaToObject.Z, 0.000001f))
        {
            const vector3df delta = followed.getAbsolutePosition() - node.getAbsolutePosition();
            matrix4 rotation;
            rotation.setRotationDegrees(followed.getRotation());
            InitialDeltaToObject = inverseRotate(rotation, delta);
        }

        const float timeDiff = float(timeMs - LastAnimationTime);
        LastAnimationTime = timeMs;
        vector3df finalPos = node.getPosition();

        if (FollowMode == 0)
        {
            SetAnimatorCameraTarget(node, target);
            return;
        }
        else if (FollowMode == 2)
        {
            finalPos = followed.getAbsolutePosition() - InitialDeltaToObject;
        }
        else if (FollowMode == 1)
        {
            matrix4 rotation;
            rotation.setRotationDegrees(followed.getRotation());
            matrix4 additionalRotation;
            additionalRotation.setRotationDegrees(AdditionalRotationForLooking);
            rotation = rotation * additionalRotation;
            const vector3df desiredPos = followed.getAbsolutePosition() - rotate(rotation, InitialDeltaToObject);
            const float distance = node.getAbsolutePosition().getDistanceFrom(desiredPos);
            if (iszero(FollowSmoothingSpeed, 0.000001f) || distance > InitialDeltaToObject.getLength() * 2.2f)
                finalPos = desiredPos;
            else
            {
                float distanceToMove = sqrt(distance) * (timeDiff / 1000.0f) * FollowSmoothingSpeed;
                if (distanceToMove > distance)
                    distanceToMove = distance;
                vector3df move = desiredPos - node.getPosition();
                move.setLength(distanceToMove);
                finalPos = node.getPosition() + move;
            }
        }

        if (CollideWithWorld && finalPos != node.getPosition())
        {
            vector3df rayVector = finalPos - target;
            const float wantedDistance = rayVector.getLength();
            const float clearance = InitialDeltaToObject.getLength() / 10.0f;
            rayVector.setLength(clearance);
            vector3df hit;
            IrrAPI::SceneSystem::SceneManager@ manager = node.getSceneManager();
            PhysicsSimulation@ simulation = manager is null ? null : manager.getPhysicsSimulation();
            if (simulation !is null && simulation.collidesRayWithWorld(target, finalPos + rayVector, hit))
            {
                vector3df collisionVector = hit - target;
                float collisionDistance = collisionVector.getLength();
                if (collisionDistance < clearance)
                    collisionDistance = clearance;
                collisionDistance -= clearance;
                if (collisionDistance > wantedDistance)
                    collisionDistance = wantedDistance;
                collisionVector.setLength(collisionDistance);
                finalPos = target + collisionVector;
            }
        }

        if (finalPos != node.getPosition())
        {
            AnimatorCollisionResponse@ collision = node.findAnimatorOf<AnimatorCollisionResponse>();
            if (CollideWithWorld && collision !is null)
                collision.moveTo(node, finalPos);
            else
                node.setPosition(finalPos);
        }
        node.updateAbsolutePosition();
        SetAnimatorCameraTarget(node, target);
    }

    private vector3df rotate(const matrix4 &in m, const vector3df &in v) const
    {
        return vector3df(v.X * m.getElement(0, 0) + v.Y * m.getElement(1, 0) + v.Z * m.getElement(2, 0),
                         v.X * m.getElement(0, 1) + v.Y * m.getElement(1, 1) + v.Z * m.getElement(2, 1),
                         v.X * m.getElement(0, 2) + v.Y * m.getElement(1, 2) + v.Z * m.getElement(2, 2));
    }

    private vector3df inverseRotate(const matrix4 &in m, const vector3df &in v) const
    {
        return vector3df(v.X * m.getElement(0, 0) + v.Y * m.getElement(0, 1) + v.Z * m.getElement(0, 2),
                         v.X * m.getElement(1, 0) + v.Y * m.getElement(1, 1) + v.Z * m.getElement(1, 2),
                         v.X * m.getElement(2, 0) + v.Y * m.getElement(2, 1) + v.Z * m.getElement(2, 2));
    }

    private void resetFollowState()
    {
        ResolvedNodeId = -1;
        FirstUpdate = true;
        LastAnimationTime = 0;
        InitialDeltaToObject = vector3df(0.0f, 0.0f, 0.0f);
        DeltaToCenterOfFollowObject = vector3df(0.0f, 0.0f, 0.0f);
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteS32(SceneNodeIDToFollow);
        serializer.Write3DVectF(AdditionalRotationForLooking);
        serializer.WriteS32(FollowMode);
        serializer.WriteF32(FollowSmoothingSpeed);
        serializer.WriteF32(TargetHeight);
        serializer.WriteS32(CollideWithWorld ? 1 : 0);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        SceneNodeIDToFollow = deserializer.ReadS32();
        AdditionalRotationForLooking = deserializer.Read3DVectF();
        FollowMode = deserializer.ReadS32();
        FollowSmoothingSpeed = deserializer.ReadF32();
        TargetHeight = deserializer.ReadF32();
        CollideWithWorld = (deserializer.ReadS32() & 1) != 0;
        resetFollowState();
    }

    void serializeAttributes(IAttributes@ attributes)
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        ISceneNode@ anchor = proxy is null ? null : proxy.getAnimatedNode();
        if (anchor is null)
            @anchor = getRootSceneNode();
        ISceneNode@ followed = anchor is null || SceneNodeIDToFollow == -1 ? null : internal_GameAINodeById(anchor, SceneNodeIDToFollow);
        array<string> nodes = {"", "<select>"};
        if (followed !is null)
            nodes.insertLast(followed.getName());
        internal_AddAttributeEnum(attributes, "Object to Follow", followed is null ? 3 : 2, nodes);

        array<string> modes = {"Fixed, don't move", "Follow from behind", "Follow from behind, fixed rotation"};
        internal_AddAttributeEnum(attributes, "FollowMode", FollowMode, modes);
        attributes.addVector3d("AdditionalRotationForLooking", AdditionalRotationForLooking);
        if (FollowMode == 1)
            attributes.addFloat("FollowSmoothingSpeed", FollowSmoothingSpeed);
        attributes.addFloat("TargetHeight", TargetHeight);
        attributes.addBool("CollideWithWorld", CollideWithWorld);
    }

    void deserializeAttributes(IAttributes@ attributes)
    {
        string selection;
        attributes.getAttributeAsString("Object to Follow", selection);
        IAttributes@ value = CreateAttributes();
        value.addString("id", selection);
        int id = 0;
        value.getAttributeAsInt("id", id);
        int oldId = SceneNodeIDToFollow;
        if (id >= 10)
            SceneNodeIDToFollow = id;
        else if (id != 0)
            SceneNodeIDToFollow = -1;
        if (SceneNodeIDToFollow != oldId)
            resetFollowState();

        array<string> modes = {"Fixed, don't move", "Follow from behind", "Follow from behind, fixed rotation"};
        FollowMode = internal_ReadAttributeEnum(attributes, "FollowMode", modes);
        attributes.getAttributeAsVector3d("AdditionalRotationForLooking", AdditionalRotationForLooking);
        if (attributes.attributeExists("FollowSmoothingSpeed"))
            attributes.getAttributeAsFloat("FollowSmoothingSpeed", FollowSmoothingSpeed);
        attributes.getAttributeAsFloat("TargetHeight", TargetHeight);
        CollideWithWorld = attributes.getAttributeAsBool("CollideWithWorld");
    }

    INativeBridge@ createClone()
    {
        AnimatorThirdPersonCamera@ clone = AnimatorThirdPersonCamera();
        clone.SceneNodeIDToFollow = SceneNodeIDToFollow;
        clone.AdditionalRotationForLooking = AdditionalRotationForLooking;
        clone.FollowMode = FollowMode;
        clone.FollowSmoothingSpeed = FollowSmoothingSpeed;
        clone.TargetHeight = TargetHeight;
        clone.CollideWithWorld = CollideWithWorld;
        return clone;
    }

    IAction@ findAction(ICCActionType type)
    {
        return null;
    }

    void replaceAllReferencedIds(int oldId, int newId)
    {
        if (SceneNodeIDToFollow == oldId)
        {
            SceneNodeIDToFollow = newId;
            resetFollowState();
        }
    }

    void setCollidesWithWorld(bool collides)
    {
        CollideWithWorld = collides;
    }

    int SceneNodeIDToFollow = -1;
    vector3df AdditionalRotationForLooking;
    int FollowMode = 1;
    float FollowSmoothingSpeed = 15.0f;
    float TargetHeight = 0.0f;
    bool CollideWithWorld = true;

    private int ResolvedNodeId = -1;
    private bool FirstUpdate = true;
    private uint LastAnimationTime = 0;
    private vector3df InitialDeltaToObject;
    private vector3df DeltaToCenterOfFollowObject;
}