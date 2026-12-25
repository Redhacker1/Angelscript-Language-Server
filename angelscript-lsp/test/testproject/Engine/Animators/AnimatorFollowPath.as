shared class AnimatorFollowPath : Animator, ISerializable, IScriptCloneable, IScriptAttributeSerializable, IScriptAnimatorActions
{
    void animate(ISceneNode@ node, uint timeMs)
    {
        if (node is null || TimeNeeded == 0)
            return;

        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null)
            return;
        IrrAPI::SceneSystem::SceneManager@ manager = proxy.getSceneManager();
        if (manager is null)
            return;

        if (!proxy.isSameAnimatedNode(node))
        {
            PathIsAnimatedNode = false;
            if (PathNodeToFollow is node)
            {
                @PathNodeToFollow = null;
                PathIsAnimatedNode = true;
            }
            IsCamera = manager.isPathCamera(node);
            return;
        }

        ISceneNode@ pathNode = linkWithPath(manager, node);
        IPathSceneNode@ path = cast<IPathSceneNode@>(pathNode);
        if (path is null)
            return;

        if (IsCamera && OnlyMoveWhenCameraActive)
        {
            const bool oldActive = !LastTimeCameraWasInactive;
            if (!manager.isActivePathCamera(node))
            {
                if (path.getPathNodeCount() != 0)
                    node.setPosition(path.getPathNodePosition(0));
                LastTimeCameraWasInactive = true;
                return;
            }
            LastTimeCameraWasInactive = false;
            if (StartTime == 0 || !oldActive)
                StartTime = timeMs;
        }

        if (StartTime == 0)
            StartTime = manager.getStartTime();

        float percentageDone = float(timeMs - StartTime + uint(TimeDisplacement)) / float(TimeNeeded);
        if (percentageDone > 1.0f && !path.isClosedCircle())
        {
            switch (EndMode)
            {
            case 0:
                percentageDone = percentageDone % 1.0f;
                break;
            case 1:
                percentageDone = 1.0f;
                break;
            case 2:
                percentageDone = 1.0f;
                if (!SwitchedToNextCamera)
                {
                    manager.switchToPathCamera(CameraToSwitchTo);
                    SwitchedToNextCamera = true;
                }
                break;
            case 3:
                if (percentageDone > LastPercentageDoneActionFired + 1.0f && ActionHandler !is null && !proxy.isInEditor())
                {
                    proxy.executeAction(ActionHandler, node);
                    LastPercentageDoneActionFired = percentageDone;
                }
                percentageDone = percentageDone % 1.0f;
                break;
            case 4:
                percentageDone = 1.0f;
                if (!ActionFired && ActionHandler !is null && !proxy.isInEditor())
                {
                    proxy.executeAction(ActionHandler, node);
                    ActionFired = true;
                }
                break;
            }
        }
        else
            SwitchedToNextCamera = false;

        const vector3df pos = path.getPointOnPath(percentageDone);
        node.setPosition(pos);

        if (LookIntoMovementDirection && path.getPathNodeCount() != 0)
        {
            const vector3df nextPos = path.getPointOnPath(percentageDone + 0.001f);
            if (!iszero(nextPos.getDistanceFrom(pos), 0.000001f))
            {
                vector3df lookVector = nextPos - pos;
                lookVector.setLength(100.0f);
                if (IsCamera)
                    manager.setPathCameraTarget(node, pos + lookVector);
                else
                {
                    matrix4 rotation;
                    rotation.setRotationDegrees(lookVector.getHorizontalAngle());
                    matrix4 additionalRotation;
                    additionalRotation.setRotationDegrees(AdditionalRotation);
                    rotation = rotation * additionalRotation;
                    node.setRotation(rotation.getRotationDegrees());
                }
            }
        }
    }

    ISceneNode@ linkWithPath(IrrAPI::SceneSystem::SceneManager@ manager, ISceneNode@ node)
    {
        if (TriedToLinkWithPath || PathToFollow.length() == 0)
        {
            if (PathIsAnimatedNode)
                return node;
            return PathNodeToFollow;
        }

        ISceneNode@ path = manager.findNodeByName(PathToFollow);
        if (path is null || cast<IPathSceneNode@>(path) is null)
            TriedToLinkWithPath = true;
        else if ((PathIsAnimatedNode && path !is node) || (!PathIsAnimatedNode && PathNodeToFollow !is path))
        {
            PathIsAnimatedNode = path is node;
            if (PathIsAnimatedNode)
                @PathNodeToFollow = null;
            else
                @PathNodeToFollow = path;
            PathToFollow = path.getName();
            StartTime = 0;
        }
        if (PathIsAnimatedNode)
            return node;
        return PathNodeToFollow;
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteS32(TimeNeeded);
        serializer.WriteBool(LookIntoMovementDirection);
        serializer.WriteString(PathToFollow);
        serializer.WriteBool(OnlyMoveWhenCameraActive);
        serializer.Write3DVectF(AdditionalRotation);
        serializer.WriteByte(uint8(EndMode));
        serializer.WriteString(CameraToSwitchTo);
        const int flags = TimeDisplacement != 0 ? 1 : 0;
        serializer.WriteS32(flags);
        if ((flags & 1) != 0)
            serializer.WriteS32(TimeDisplacement);
        if (EndMode == 3 || EndMode == 4)
        {
            serializer.WriteS32(ActionHandler is null ? 0 : 1);
            if (ActionHandler !is null)
                ActionHandler.serialize(serializer);
        }
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        TimeNeeded = deserializer.ReadS32();
        LookIntoMovementDirection = deserializer.ReadBool();
        PathToFollow = deserializer.ReadString();
        OnlyMoveWhenCameraActive = deserializer.ReadBool();
        AdditionalRotation = deserializer.Read3DVectF();
        EndMode = int(deserializer.ReadByte());
        CameraToSwitchTo = deserializer.ReadString();
        const int flags = deserializer.ReadS32();
        TimeDisplacement = (flags & 1) != 0 ? deserializer.ReadS32() : 0;
        @ActionHandler = null;
        if ((EndMode == 3 || EndMode == 4) && deserializer.ReadS32() != 0)
        {
            ICCActionHandler@ handler = ICCActionHandler();
            handler.deserialize(deserializer);
            @ActionHandler = handler;
        }

        @PathNodeToFollow = null;
        PathIsAnimatedNode = false;
        StartTime = 0;
        TriedToLinkWithPath = false;
        LastTimeCameraWasInactive = true;
        SwitchedToNextCamera = false;
        ActionFired = false;
        LastPercentageDoneActionFired = 0.0f;
    }

    void serializeAttributes(IAttributes@ attributes)
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        IrrAPI::SceneSystem::SceneManager@ manager = proxy is null ? null : proxy.getSceneManager();
        internal_AddNodeNameEnum(attributes, manager, "PathToFollow", PathToFollow, int(NodeType::Path));

        attributes.addInt("TimeNeeded(ms)", TimeNeeded);
        attributes.addBool("LookIntoMovementDirection", LookIntoMovementDirection);
        if (LookIntoMovementDirection && !IsCamera)
            attributes.addVector3d("AdditionalRotation", AdditionalRotation);
        if (IsCamera)
            attributes.addBool("OnlyMoveWhenCameraActive", OnlyMoveWhenCameraActive);
        if (!IsCamera || !OnlyMoveWhenCameraActive)
            attributes.addInt("TimeDisplacement", TimeDisplacement);

        ISceneNode@ pathNode = PathNodeToFollow;
        if (PathIsAnimatedNode && proxy !is null)
            @pathNode = proxy.getAnimatedNode();
        IPathSceneNode@ path = cast<IPathSceneNode@>(pathNode);
        if (path !is null && !path.isClosedCircle())
        {
            array<string> modes = {"Start Again", "Stop", "Switch To Camera", "Start Again and do Action", "Stop and do Action"};
            internal_AddAttributeEnum(attributes, "WhenEndReached", EndMode, modes);
            if (EndMode == 2)
                internal_AddNodeNameEnum(attributes, manager, "Camera", CameraToSwitchTo, int(NodeType::FlaceCamera));
            if (EndMode == 3 || EndMode == 4)
                internal_GameAIAddHandler(attributes, "Action", ActionHandler);
        }
    }

    void deserializeAttributes(IAttributes@ attributes)
    {
        if (attributes.attributeExists("PathToFollow"))
        {
            attributes.getAttributeAsString("PathToFollow", PathToFollow);
            if (PathToFollow.length() == 0)
            {
                @PathNodeToFollow = null;
                PathIsAnimatedNode = false;
            }
        }
        attributes.getAttributeAsInt("TimeNeeded(ms)", TimeNeeded);
        LookIntoMovementDirection = attributes.getAttributeAsBool("LookIntoMovementDirection");
        if (IsCamera)
            OnlyMoveWhenCameraActive = attributes.getAttributeAsBool("OnlyMoveWhenCameraActive");
        if (attributes.attributeExists("TimeDisplacement"))
            attributes.getAttributeAsInt("TimeDisplacement", TimeDisplacement);
        if (attributes.attributeExists("AdditionalRotation"))
            attributes.getAttributeAsVector3d("AdditionalRotation", AdditionalRotation);
        if (attributes.attributeExists("WhenEndReached"))
        {
            array<string> modes = {"Start Again", "Stop", "Switch To Camera", "Start Again and do Action", "Stop and do Action"};
            EndMode = internal_ReadAttributeEnum(attributes, "WhenEndReached", modes);
        }
        if (attributes.attributeExists("Camera"))
            attributes.getAttributeAsString("Camera", CameraToSwitchTo);
        @ActionHandler = internal_GameAIReadHandler(attributes, "Action", ActionHandler);

        TriedToLinkWithPath = false;
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy !is null)
        {
            IrrAPI::SceneSystem::SceneManager@ manager = proxy.getSceneManager();
            ISceneNode@ node = proxy.getAnimatedNode();
            if (manager !is null && node !is null)
                linkWithPath(manager, node);
        }
    }

    INativeBridge@ createClone()
    {
        AnimatorFollowPath@ clone = AnimatorFollowPath();
        clone.TimeNeeded = TimeNeeded;
        clone.LookIntoMovementDirection = LookIntoMovementDirection;
        clone.OnlyMoveWhenCameraActive = OnlyMoveWhenCameraActive;
        clone.PathToFollow = PathToFollow;
        clone.TimeDisplacement = TimeDisplacement;
        clone.AdditionalRotation = AdditionalRotation;
        clone.EndMode = EndMode;
        clone.CameraToSwitchTo = CameraToSwitchTo;
        if (ActionHandler !is null)
            @clone.ActionHandler = ActionHandler.createClone();
        return clone;
    }

    IAction@ findAction(ICCActionType type)
    {
        if (ActionHandler is null)
            return null;
        return ActionHandler.findAction(type);
    }

    void replaceAllReferencedIds(int oldId, int newId)
    {
        if (ActionHandler !is null)
            ActionHandler.replaceAllReferencedIds(oldId, newId);
    }

    int TimeNeeded = 5000;
    bool LookIntoMovementDirection = false;
    bool OnlyMoveWhenCameraActive = true;
    string PathToFollow;
    int TimeDisplacement = 0;
    vector3df AdditionalRotation;
    int EndMode = 0;
    string CameraToSwitchTo;
    ICCActionHandler@ ActionHandler;

    uint StartTime = 0;
    bool TriedToLinkWithPath = false;
    bool IsCamera = false;
    ISceneNode@ PathNodeToFollow;
    bool PathIsAnimatedNode = false;
    bool LastTimeCameraWasInactive = true;
    bool SwitchedToNextCamera = false;
    bool ActionFired = false;
    float LastPercentageDoneActionFired = 0.0f;
}