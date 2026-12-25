shared class AnimatorRotation : Animator, ISerializable
{

    float PI = 3.14159;
    float RADTODEG = 360 / (PI * 2);
    float DEGTORAD = PI / 180.0;

    int debugCounter = 0;

    AnimatorRotation(uint time, const vector3df &in rotation)
    {
        Rotation = rotation;
        StartTime = time;
        RotateToTargetAndStop = false;
        RotateToTargetEndTime = 0;
    }

    ~AnimatorRotation()
    {
        //DestroyNativeAnimatorHandle();
        print("Destroying Script-side AnimatorRotation after: " + toString(debugCounter) + " Frames called" );
    }

    void animate(ISceneNode@ node, uint timeMs)
    {
        log("Hello~!", ELOG_LEVEL::ELL_NONE);
        if (node is null)
            return;

        const uint diffTime = timeMs - StartTime;
        debugCounter += 1;

        if (!RotateToTargetAndStop)
        {
            if (diffTime != 0)
            {
                // normal, continuous rotation
                vector3df newRot = node.getRotation();
                newRot += Rotation * (float(diffTime) / 10.0);
                node.setRotation(newRot);
                StartTime = timeMs;
            }
        }
        else
        {
            // rotate to a target rotation and then stop
            if (int(RotateToTargetEndTime) - int(StartTime) <= 0)
            {
                return;
            }

            float interpol = float(timeMs - StartTime) / float(RotateToTargetEndTime - StartTime);
            if (interpol > 1.0)
            {
                // end reached, remove animator
                node.setRotation(Rotation);
                node.removeAnimator(this);
            }
            else
            {
                // interpolate using quaternion slerp
                quaternion q1(Rotation * DEGTORAD);
                quaternion q2(BeginRotation * DEGTORAD);
                q2.slerp(q2, q1, interpol);

                vector3df newRot;
                q2.toEuler(newRot);
                node.setRotation(newRot * RADTODEG);

            }
        }
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.Write3DVectF(Rotation);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        Rotation = deserializer.Read3DVectF();
    }

    void serializeAttributes(IAttributes@ attributesIn)
    {
        attributesIn.addVector3d("Rotation", Rotation);
    }

    void deserializeAttributes(IAttributes@ attributesIn)
    {
        attributesIn.getAttributeAsVector3d("Rotation", Rotation);
    }

    AnimatorRotation@ createClone()
    {
        return AnimatorRotation(StartTime, Rotation);
    }

    void setRotateToTargetAndStop(const vector3df &in targetRot, const vector3df &in beginRot, uint endTime)
    {
        RotateToTargetAndStop = true;
        Rotation = targetRot;
        BeginRotation = beginRot;
        RotateToTargetEndTime = endTime;
    }

    vector3df Rotation;
    vector3df BeginRotation;
    uint StartTime;
    uint RotateToTargetEndTime;
    bool RotateToTargetAndStop;
}