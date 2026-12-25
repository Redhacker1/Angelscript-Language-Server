// Scene/engine primitives; the actor supplies the scene for each operation.
shared interface IGameAIHost
{
    ISceneNode@ rootNode(ISceneNode@ actor);
    ISceneNode@ nodeById(ISceneNode@ actor, int id);
    uint childCount(ISceneNode@ node);
    ISceneNode@ childAt(ISceneNode@ node, uint index);
    IGameAI@ aiOnNode(ISceneNode@ node);
    bool isCollisionMesh(ISceneNode@ node);
    bool worldRayBlocked(IAnimator@ animator, ISceneNode@ actor, const line3df &in ray);
    float weaponRange(IAction@ shootAction);
    uint setAnimation(ISceneNode@ actor, int animation, const string &in name);
    bool usesPhysics();
}

// Consumer-facing contract for shooting, projectiles, variables and commands.
shared interface IGameAI
{
    bool isAlive() const;
    int getHealth() const;
    void setHealth(int health);
    float getMovementSpeed() const;
    void setMovementSpeed(float speed);
    string getTags() const;
    bool isCurrentlyShooting() const;
    line3df getCurrentlyShootingLine() const;
    void OnHit(int damage, ISceneNode@ node);
    void aiCommandCancel(ISceneNode@ node);
    void aiCommandMoveTo(ISceneNode@ node, const vector3df &in position);
    void aiCommandAttack(ISceneNode@ node, ISceneNode@ target);
}

class GameAIHost : IGameAIHost
{
    ISceneNode@ rootNode(ISceneNode@ actor) { return internal_GameAIRoot(actor); }
    ISceneNode@ nodeById(ISceneNode@ actor, int id) { return internal_GameAINodeById(actor, id); }
    uint childCount(ISceneNode@ node) { return internal_GameAIChildCount(node); }
    ISceneNode@ childAt(ISceneNode@ node, uint index) { return internal_GameAIChildAt(node, index); }
    IGameAI@ aiOnNode(ISceneNode@ node)
    {
        IGameAI@ result;
        internal_GameAIAnimator(node, @result);
        return result;
    }
    bool isCollisionMesh(ISceneNode@ node) { return internal_GameAIIsCollisionMesh(node); }
    bool worldRayBlocked(IAnimator@ animator, ISceneNode@ actor, const line3df &in ray) { return internal_GameAIWorldRayBlocked(animator, actor, ray); }
    float weaponRange(IAction@ action) { return internal_GameAIWeaponRange(action); }
    uint setAnimation(ISceneNode@ actor, int animation, const string &in name) { return internal_GameAISetAnimation(actor, animation, name); }
    bool usesPhysics() { return internal_GameAIUsesPhysics(); }
}

// PathSceneNode is currently module-local, so this class must also be module-local.
class AnimatorGameAI : Animator, ISerializable, IScriptCloneable, IScriptAttributeSerializable, IScriptAnimatorActions, IGameAI
{
    AnimatorGameAI()
    {
        @Host = GameAIHost();
        LastTime = uint(IrrAPI::Time::getVirtualTimeMS());
    }

    void setNode(ISceneNode@ node)
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy !is null) proxy.isSameAnimatedNode(node);
        if (node !is null)
        {
            node.updateAbsolutePosition();
            StartPositionOfActor = node.getAbsolutePosition();
        }
        LastTime = uint(IrrAPI::Time::getVirtualTimeMS());
        if (node is null || proxy is null) return;

        bool fillStand = StandAnimation.isEmpty();
        bool fillWalk = WalkAnimation.isEmpty();
        bool fillDie = DieAnimation.isEmpty();
        bool fillAttack = AttackAnimation.isEmpty();
        int standScore = 0, walkScore = 0, attackScore = 0;
        int count = internal_GameAIEditorAnimationCount(proxy, node);
        for (int i = 0; i < count; ++i)
        {
            string name = internal_GameAIEditorAnimationName(proxy, node, i);
            string lower = name.toLower();
            if (fillStand)
            {
                if (lower == "stand" && standScore < 100) { standScore = 100; StandAnimation = name; }
                if (lower.findFirst("stand") != -1 && standScore < 10) { standScore = 10; StandAnimation = name; }
            }
            if (fillWalk)
            {
                if (lower == "walk" && walkScore < 100) { walkScore = 100; WalkAnimation = name; }
                if (lower.findFirst("walk") != -1 && walkScore < 10) { walkScore = 10; WalkAnimation = name; }
                if (lower.findFirst("run") != -1 && walkScore < 5) { walkScore = 5; WalkAnimation = name; }
            }
            if (fillDie && lower.findFirst("die") != -1) DieAnimation = name;
            if (fillAttack)
            {
                if (lower == "attack" && attackScore < 100) { attackScore = 100; AttackAnimation = name; }
                if (lower == "pistol_shot" && attackScore < 90) { attackScore = 90; AttackAnimation = name; }
                if (lower.findFirst("shoot") != -1 && attackScore < 80) { attackScore = 80; AttackAnimation = name; }
                if (lower.findFirst("attack") != -1 && attackScore < 10) { attackScore = 10; AttackAnimation = name; }
            }
        }
    }

    void reset()
    {
        setNode(null);
    }

    void setHost(IGameAIHost@ host)
    {
        @Host = host;
    }

    uint setAnimation(ISceneNode@ node, int animation)
    {
        if (Host is null)
            return 0;
        string name;
        if (animation == 0) name = StandAnimation;
        else if (animation == 1) name = WalkAnimation;
        else if (animation == 2) name = AttackAnimation;
        else name = DieAnimation;
        return Host.setAnimation(node, animation, name);
    }

    void animateRotation(ISceneNode@ node, int elapsed, vector3df look, int speed)
    {
        if (node is null || node.getType() == NodeType::FlaceCamera)
            return;
        if (!CanFly)
            look.Y = 0;
        matrix4 rotation;
        rotation.setRotationDegrees(look.getHorizontalAngle());
        matrix4 additional;
        additional.setRotationDegrees(AdditionalRotationForLooking);
        rotation = rotation * additional;
        vector3df wanted = rotation.getRotationDegrees();
        float factor = speed <= 0 ? 1.0f : float(elapsed) / float(speed);
        if (factor < 0) factor = 0;
        if (factor > 1) factor = 1;
        quaternion q1(wanted * 0.017453292519943295f);
        quaternion q2(node.getRotation() * 0.017453292519943295f);
        q2.slerp(q2, q1, factor);
        q2.toEuler(wanted);
        node.setRotation(wanted * 57.29577951308232f);
    }

    float characterWidth(ISceneNode@ node)
    {
        if (node is null)
            return 10;
        vector3df size = node.getTransformedBoundingBox().getExtent();
        size.Y = 0;
        return size.getLength();
    }

    void moveToTarget(ISceneNode@ node, const vector3df &in target, const vector3df &in position, uint now)
    {
        CurrentCommand = 1;
        CurrentCommandTargetPos = target;
        CurrentCommandStartTime = now;
        BeginPositionWhenStartingCurrentCommand = position;
        ExpectedMovementPosNotReachedCounter = 0;
        CurrentCommandTicksDone = 0;
        CurrentCommandExpectedTickCount = 0;
        setAnimation(node, 1);
    }

    void attackTarget(ISceneNode@ node, ISceneNode@ targetNode, const vector3df &in target, const vector3df &in position, uint now)
    {
        CurrentCommand = 2;
        CurrentCommandTargetPos = target;
        CurrentCommandStartTime = now;
        BeginPositionWhenStartingCurrentCommand = position;
        ExpectedMovementPosNotReachedCounter = 0;
        CurrentCommandTicksDone = 0;
        CurrentCommandExpectedTickCount = 500;
        AttackCommandExecuted = false;
        uint duration = setAnimation(node, 2);
        if (duration != 0)
            CurrentCommandExpectedTickCount = duration;
    }

    void die(ISceneNode@ node, const vector3df &in position, uint now)
    {
        CurrentCommand = 3;
        CurrentCommandStartTime = now;
        BeginPositionWhenStartingCurrentCommand = position;
        ExpectedMovementPosNotReachedCounter = 0;
        CurrentCommandTicksDone = 0;
        CurrentCommandExpectedTickCount = 500;
        setAnimation(node, 3);
    }

    ISceneNode@ findNearestTarget(ISceneNode@ node, const vector3df &in position, float maxDistance)
    {
        if (node is null || !node.isVisible())
            return null;
        ISceneNode@ result;
        float distance = position.getDistanceFrom(node.getAbsolutePosition());
        if (distance < maxDistance)
        {
            IGameAI@ ai = Host.aiOnNode(node);
            if (ai !is null && ai !is this && ai.isAlive() && ai.getTags().findFirst(AttacksAIWithTags) != -1)
            {
                maxDistance = distance;
                @result = node;
            }
        }
        uint count = Host.childCount(node);
        for (uint i = 0; i < count; ++i)
        {
            ISceneNode@ childResult = findNearestTarget(Host.childAt(node, i), position, maxDistance);
            if (childResult !is null)
            {
                @result = childResult;
                maxDistance = position.getDistanceFrom(childResult.getAbsolutePosition());
            }
        }
        return result;
    }

    bool isNodeVisibleFromNode(ISceneNode@ target, ISceneNode@ actor)
    {
        if (target is null || actor is null)
            return false;
        if (Host is null)
            return true;
        vector3df pos1 = target.getTransformedBoundingBox().getCenter();
        vector3df pos2 = actor.getTransformedBoundingBox().getCenter();
        if (Host.isCollisionMesh(actor))
        {
            float extent = actor.getNodeBoundingBox().getExtent().getLength();
            vector3df direction = pos2 - pos1;
            direction.normalize();
            pos1 += direction * (extent * 1.02f);
        }
        return !Host.worldRayBlocked(internal_GetAnimProxy(this), actor, line3df(pos1, pos2));
    }

    bool nextPathPoint(ISceneNode@ actor, vector3df &out position)
    {
        if (Host is null || PathIdToFollow == -1)
            return false;
        ISceneNode@ node = Host.nodeById(actor, PathIdToFollow);
        if (node is null)
            return false;
        IPathSceneNode@ path = cast<IPathSceneNode@>(node);
        if (path is null)
            return false;
        int count = path.getPathNodeCount();
        if (count <= 0)
            return false;
        if (NextPathPointToGoTo < 0 || NextPathPointToGoTo >= count)
            NextPathPointToGoTo = 0;
        position = path.getPathNodePosition(NextPathPointToGoTo);
        ++NextPathPointToGoTo;
        return true;
    }

    ISceneNode@ scanForAttackTargetIfNeeded(ISceneNode@ actor, uint now, const vector3df &in position)
    {
        if (ActivationRadius <= 0 || actor is null || AttacksAIWithTags.isEmpty() || Host is null)
            return null;
        if (NextAttackTargetScanTime != 0 && now <= NextAttackTargetScanTime)
            return null;
        ISceneNode@ target = findNearestTarget(Host.rootNode(actor), position, ActivationRadius);
        NextAttackTargetScanTime = now + 500 + uint(Randomizer.NextUInt(1000));
        return target;
    }

    void animate(ISceneNode@ node, uint timeMs) override
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null)
            return;
        if (!proxy.isSameAnimatedNode(node))
            setNode(node);
        if (node is null || proxy.isInEditor())
            return;

        uint diff = timeMs - LastTime;
        if (diff > 500) diff = 500;
        LastTime = timeMs;
        vector3df currentPos = node.getAbsolutePosition();

        if (CurrentCommand == 3)
            return;
        if (CurrentCommand == 1)
        {
            if ((CurrentCommandTargetPos - currentPos).getLength() < characterWidth(node))
            {
                CurrentCommand = 0;
                setAnimation(node, 0);
            }
            else
            {
                bool cancelled = false;
                if (CurrentCommandTicksDone > 2)
                {
                    float expected = float(CurrentCommandTicksDone) * (MovementSpeed / 1000.0f);
                    float moved = (BeginPositionWhenStartingCurrentCommand - currentPos).getLength();
                    float margin = Host !is null && Host.usesPhysics() ? 2.2f : 1.2f;
                    if (moved * margin < expected && ++ExpectedMovementPosNotReachedCounter > 3)
                    {
                        CurrentCommand = 0;
                        setAnimation(node, 0);
                        cancelled = true;
                    }
                }
                if (!cancelled)
                {
                    CurrentCommandTicksDone += int(diff);
                    vector3df movement = CurrentCommandTargetPos - currentPos;
                    movement.setLength(MovementSpeed / 1000.0f * float(diff));
                    if (!CanFly) movement.Y = 0;
                    node.setPosition(node.getPosition() + movement);
                }
                animateRotation(node, int(timeMs - CurrentCommandStartTime), CurrentCommandTargetPos - currentPos, RotationSpeedMs);
            }
            return;
        }
        if (CurrentCommand == 2)
        {
            CurrentCommandTicksDone += int(diff);
            if (!AttackCommandExecuted && CurrentCommandTicksDone > int(CurrentCommandExpectedTickCount / 2))
            {
                CurrentlyShooting = true;
                proxy.executeAction(ActionHandlerOnAttack, node);
                CurrentlyShooting = false;
                AttackCommandExecuted = true;
            }
            if (CurrentCommandTicksDone > int(CurrentCommandExpectedTickCount))
                CurrentCommand = 0;
            else
            {
                int speed = RotationSpeedMs < int(CurrentCommandExpectedTickCount) ? RotationSpeedMs : int(CurrentCommandExpectedTickCount);
                animateRotation(node, int(timeMs - CurrentCommandStartTime), CurrentCommandTargetPos - currentPos, speed);
            }
            return;
        }
        if (CurrentCommand != 0 || AIType < 1 || AIType > 3)
            return;

        ISceneNode@ target = scanForAttackTargetIfNeeded(node, timeMs, currentPos);
        if (target !is null)
        {
            float range = 1000;
            if (Host !is null && ActionHandlerOnAttack !is null)
            {
                IAction@ shoot = ActionHandlerOnAttack.findAction(ICCActionType::Shoot);
                if (shoot !is null) range = Host.weaponRange(shoot);
            }
            if (!Activated)
                proxy.executeAction(ActionHandlerOnActivate, node);
            Activated = true;
            if (target.getAbsolutePosition().getDistanceFrom(currentPos) < range && isNodeVisibleFromNode(target, node))
            {
                CurrentlyShootingLine.start = node.getTransformedBoundingBox().getCenter();
                CurrentlyShootingLine.end = target.getTransformedBoundingBox().getCenter();
                attackTarget(node, target, target.getAbsolutePosition(), currentPos, timeMs);
            }
            else
                moveToTarget(node, target.getAbsolutePosition(), currentPos, timeMs);
        }
        else if ((AIType == 2 || AIType == 3) && (LastPatrolStartTime == 0 || timeMs > LastPatrolStartTime + uint(PatrolWaitTimeMs)))
        {
            vector3df position;
            if (AIType == 3)
            {
                if (!nextPathPoint(node, position))
                    return;
            }
            else
            {
                LastPatrolStartTime = timeMs;
                position = vector3df((float(Randomizer.NextUInt(1000)) / 1000.0f - 0.5f) * PatrolRadius,
                                     (float(Randomizer.NextUInt(1000)) / 1000.0f - 0.5f) * PatrolRadius,
                                     (float(Randomizer.NextUInt(1000)) / 1000.0f - 0.5f) * PatrolRadius);
                position += StartPositionOfActor;
                if (!CanFly) position.Y = StartPositionOfActor.Y;
            }
            if ((position - currentPos).getLength() >= characterWidth(node))
                moveToTarget(node, position, currentPos, timeMs);
        }
    }

    void aiCommandCancel(ISceneNode@ node)
    {
        CurrentCommand = 0;
        if (node !is null) setAnimation(node, 0);
    }

    void aiCommandMoveTo(ISceneNode@ node, const vector3df &in position)
    {
        if (node !is null)
            moveToTarget(node, position, node.getAbsolutePosition(), uint(IrrAPI::Time::getVirtualTimeMS()));
    }

    void aiCommandAttack(ISceneNode@ node, ISceneNode@ target)
    {
        if (node !is null && target !is null)
            attackTarget(node, target, target.getAbsolutePosition(), node.getAbsolutePosition(), uint(IrrAPI::Time::getVirtualTimeMS()));
    }

    void OnHit(int damage, ISceneNode@ node)
    {
        if (node is null || Health == 0) return;
        Health -= damage;
        if (Health < 0) Health = 0;
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (Health == 0)
        {
            if (proxy !is null) proxy.executeAction(ActionHandlerOnDie, node);
            die(node, node.getAbsolutePosition(), 0);
        }
        else if (proxy !is null)
            proxy.executeAction(ActionHandlerOnHit, node);
    }

    bool isAlive() const { return Health > 0; }
    int getHealth() const { return Health; }
    void setHealth(int health) { Health = health; }
    float getMovementSpeed() const { return MovementSpeed; }
    void setMovementSpeed(float speed) { MovementSpeed = speed; }
    string getTags() const { return Tags; }
    bool isCurrentlyShooting() const { return CurrentlyShooting; }
    line3df getCurrentlyShootingLine() const { return CurrentlyShootingLine; }
    void setActionHandlerOnAttack(ICCActionHandler@ handler) { @ActionHandlerOnAttack = handler; }
    void setActionHandlerOnActivate(ICCActionHandler@ handler) { @ActionHandlerOnActivate = handler; }
    void setActionHandlerOnHit(ICCActionHandler@ handler) { @ActionHandlerOnHit = handler; }
    void setActionHandlerOnDie(ICCActionHandler@ handler) { @ActionHandlerOnDie = handler; }

    IAction@ findAction(ICCActionType type)
    {
        IAction@ action;
        if (ActionHandlerOnAttack !is null) @action = ActionHandlerOnAttack.findAction(type);
        if (action !is null) return action;
        if (ActionHandlerOnActivate !is null) @action = ActionHandlerOnActivate.findAction(type);
        if (action !is null) return action;
        if (ActionHandlerOnHit !is null) @action = ActionHandlerOnHit.findAction(type);
        if (action !is null) return action;
        if (ActionHandlerOnDie !is null) @action = ActionHandlerOnDie.findAction(type);
        return action;
    }

    void replaceAllReferencedIds(int oldId, int newId)
    {
        if (PathIdToFollow == oldId) PathIdToFollow = newId;
        if (ActionHandlerOnAttack !is null) ActionHandlerOnAttack.replaceAllReferencedIds(oldId, newId);
        if (ActionHandlerOnActivate !is null) ActionHandlerOnActivate.replaceAllReferencedIds(oldId, newId);
        if (ActionHandlerOnHit !is null) ActionHandlerOnHit.replaceAllReferencedIds(oldId, newId);
        if (ActionHandlerOnDie !is null) ActionHandlerOnDie.replaceAllReferencedIds(oldId, newId);
    }

    void writeHandler(FlaceSerializer@ serializer, ICCActionHandler@ handler)
    {
        serializer.WriteS32(handler is null ? 0 : 1);
        if (handler !is null) handler.serialize(serializer);
    }

    ICCActionHandler@ readHandler(FlaceDeserializer@ deserializer, ICCActionHandler@ previous)
    {
        if (deserializer.ReadS32() == 0) return previous;
        ICCActionHandler@ handler = ICCActionHandler();
        handler.deserialize(deserializer);
        return handler;
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteS32(AIType);
        serializer.WriteF32(MovementSpeed);
        serializer.WriteF32(ActivationRadius);
        serializer.WriteBool(CanFly);
        serializer.WriteS32(Health);
        serializer.WriteString(Tags);
        serializer.WriteString(AttacksAIWithTags);
        serializer.WriteF32(PatrolRadius);
        serializer.WriteS32(RotationSpeedMs);
        serializer.Write3DVectF(AdditionalRotationForLooking);
        serializer.WriteString(StandAnimation);
        serializer.WriteString(WalkAnimation);
        serializer.WriteString(DieAnimation);
        serializer.WriteString(AttackAnimation);
        if (AIType == 3) serializer.WriteS32(PathIdToFollow);
        serializer.WriteS32(1);
        serializer.WriteS32(PatrolWaitTimeMs);
        writeHandler(serializer, ActionHandlerOnAttack);
        writeHandler(serializer, ActionHandlerOnActivate);
        writeHandler(serializer, ActionHandlerOnHit);
        writeHandler(serializer, ActionHandlerOnDie);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        AIType = deserializer.ReadS32();
        MovementSpeed = deserializer.ReadF32();
        ActivationRadius = deserializer.ReadF32();
        CanFly = deserializer.ReadBool();
        Health = deserializer.ReadS32();
        Tags = deserializer.ReadString();
        AttacksAIWithTags = deserializer.ReadString();
        PatrolRadius = deserializer.ReadF32();
        RotationSpeedMs = deserializer.ReadS32();
        AdditionalRotationForLooking = deserializer.Read3DVectF();
        StandAnimation = deserializer.ReadString();
        WalkAnimation = deserializer.ReadString();
        DieAnimation = deserializer.ReadString();
        AttackAnimation = deserializer.ReadString();
        if (AIType == 3) PathIdToFollow = deserializer.ReadS32();
        int flags = deserializer.ReadS32();
        if ((flags & 1) != 0) PatrolWaitTimeMs = deserializer.ReadS32();
        else PatrolWaitTimeMs = MovementSpeed != 0 ? int(uint(PatrolRadius / (MovementSpeed / 1000.0f))) : 10000;
        @ActionHandlerOnAttack = readHandler(deserializer, ActionHandlerOnAttack);
        @ActionHandlerOnActivate = readHandler(deserializer, ActionHandlerOnActivate);
        @ActionHandlerOnHit = readHandler(deserializer, ActionHandlerOnHit);
        @ActionHandlerOnDie = readHandler(deserializer, ActionHandlerOnDie);
    }

    INativeBridge@ createClone()
    {
        AnimatorGameAI@ copy = AnimatorGameAI();
        copy.AIType = AIType;
        copy.MovementSpeed = MovementSpeed;
        copy.ActivationRadius = ActivationRadius;
        copy.CanFly = CanFly;
        copy.Health = Health;
        copy.Tags = Tags;
        copy.AttacksAIWithTags = AttacksAIWithTags;
        copy.PatrolRadius = PatrolRadius;
        copy.PatrolWaitTimeMs = PatrolWaitTimeMs;
        copy.AdditionalRotationForLooking = AdditionalRotationForLooking;
        copy.PathIdToFollow = PathIdToFollow;
        copy.StandAnimation = StandAnimation;
        copy.WalkAnimation = WalkAnimation;
        copy.DieAnimation = DieAnimation;
        copy.AttackAnimation = AttackAnimation;
        @copy.Host = Host;
        if (ActionHandlerOnAttack !is null) @copy.ActionHandlerOnAttack = ActionHandlerOnAttack.createClone();
        if (ActionHandlerOnActivate !is null) @copy.ActionHandlerOnActivate = ActionHandlerOnActivate.createClone();
        if (ActionHandlerOnHit !is null) @copy.ActionHandlerOnHit = ActionHandlerOnHit.createClone();
        if (ActionHandlerOnDie !is null) @copy.ActionHandlerOnDie = ActionHandlerOnDie.createClone();
        return copy;
    }

    void serializeAttributes(IAttributes@ attributes)
    {
        internal_GameAIAddMode(attributes, AIType);
        if (AIType == 2) attributes.addFloat("PatrolRadius", PatrolRadius);
        if (AIType == 2 || AIType == 3) attributes.addInt("PatrolWaitTimeMs", PatrolWaitTimeMs);
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (AIType == 3) internal_GameAIAddPath(attributes, proxy, PathIdToFollow);
        attributes.addInt("Health", Health);
        attributes.addFloat("MovementSpeed", MovementSpeed);
        attributes.addString("Tags", Tags);
        attributes.addString("AttacksActorsWithTags", AttacksAIWithTags);
        attributes.addBool("CanFly", CanFly);
        attributes.addFloat("ActivationRadius", ActivationRadius);
        internal_GameAIAddAnimations(attributes, proxy, StandAnimation, WalkAnimation, DieAnimation, AttackAnimation);
        internal_GameAIAddHandler(attributes, "ActionOnAttack", ActionHandlerOnAttack);
        internal_GameAIAddHandler(attributes, "ActionOnActivate", ActionHandlerOnActivate);
        internal_GameAIAddHandler(attributes, "ActionOnHit", ActionHandlerOnHit);
        internal_GameAIAddHandler(attributes, "ActionOnDie", ActionHandlerOnDie);
        attributes.addVector3d("AdditionalRotationForLooking", AdditionalRotationForLooking);
    }

    void deserializeAttributes(IAttributes@ input)
    {
        AIType = internal_GameAIReadMode(input);
        input.getAttributeAsInt("Health", Health);
        input.getAttributeAsFloat("MovementSpeed", MovementSpeed);
        input.getAttributeAsString("Tags", Tags);
        input.getAttributeAsString("AttacksActorsWithTags", AttacksAIWithTags);
        AttacksAIWithTags = internal_GameAITrim(AttacksAIWithTags);
        CanFly = input.getAttributeAsBool("CanFly");
        input.getAttributeAsFloat("ActivationRadius", ActivationRadius);
        if (input.attributeExists("PatrolRadius")) input.getAttributeAsFloat("PatrolRadius", PatrolRadius);
        if (input.attributeExists("PatrolWaitTimeMs")) input.getAttributeAsInt("PatrolWaitTimeMs", PatrolWaitTimeMs);
        if (input.attributeExists("PathToFollow")) PathIdToFollow = internal_GameAIReadPath(input, internal_GetAnimProxy(this));
        StandAnimation = internal_GameAIReadEnum(input, "StandAnimation");
        WalkAnimation = internal_GameAIReadEnum(input, "WalkAnimation");
        DieAnimation = internal_GameAIReadEnum(input, "DieAnimation");
        AttackAnimation = internal_GameAIReadEnum(input, "AttackAnimation");
        @ActionHandlerOnAttack = internal_GameAIReadHandler(input, "ActionOnAttack", ActionHandlerOnAttack);
        @ActionHandlerOnActivate = internal_GameAIReadHandler(input, "ActionOnActivate", ActionHandlerOnActivate);
        @ActionHandlerOnHit = internal_GameAIReadHandler(input, "ActionOnHit", ActionHandlerOnHit);
        @ActionHandlerOnDie = internal_GameAIReadHandler(input, "ActionOnDie", ActionHandlerOnDie);
        input.getAttributeAsVector3d("AdditionalRotationForLooking", AdditionalRotationForLooking);
    }

    int AIType = 2;
    float MovementSpeed = 50;
    float ActivationRadius = 200;
    bool CanFly = false;
    int Health = 100;
    string Tags = "anyactor";
    string AttacksAIWithTags = "anyactor";
    float PatrolRadius = 150;
    int PatrolWaitTimeMs = 4000;
    int RotationSpeedMs = 500;
    vector3df AdditionalRotationForLooking;
    int PathIdToFollow = 0;
    string StandAnimation;
    string WalkAnimation;
    string DieAnimation;
    string AttackAnimation;
    ICCActionHandler@ ActionHandlerOnAttack;
    ICCActionHandler@ ActionHandlerOnActivate;
    ICCActionHandler@ ActionHandlerOnHit;
    ICCActionHandler@ ActionHandlerOnDie;
    IGameAIHost@ Host;
    int CurrentCommand = 0;
    uint NextAttackTargetScanTime = 0;
    uint LastPatrolStartTime = 0;
    vector3df CurrentCommandTargetPos;
    uint CurrentCommandStartTime = 0;
    int CurrentCommandTicksDone = 0;
    uint CurrentCommandExpectedTickCount = 0;
    vector3df BeginPositionWhenStartingCurrentCommand;
    bool AttackCommandExecuted = false;
    bool Activated = false;
    bool CurrentlyShooting = false;
    line3df CurrentlyShootingLine;
    int NextPathPointToGoTo = 0;
    int ExpectedMovementPosNotReachedCounter = 0;
    uint LastTime = 0;
    vector3df StartPositionOfActor;
    Random Randomizer = Random();
}